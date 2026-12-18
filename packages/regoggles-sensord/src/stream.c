/* stream — see stream.h. Layout notes verified against the st_lsm6dsx
 * driver in kernel/linux-6.6-xuantie: the chip exposes TWO IIO devices
 * (accel, gyro), each with its own triggered buffer — there is no single
 * 6-axis scan, so records are merged by hardware timestamp. Scan layouts
 * are read dynamically (index + alignment); channel order is never
 * assumed. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <libubox/uloop.h>
#include "sensord.h"
#include "stream.h"
#include "ring.h"
#include "detect.h"

#define RG_MAGIC       0x52
#define RG_STREAM_IMU  3
/* .rgimu v1 (docs/reference/formats/rgimu.md): block = 20 B header + rows × 22 B.
 * Every row carries its own timestamp: the driver samples through
 * one interrupt per data-ready and loses samples when that interrupt is
 * late, so rows are not guaranteed to be evenly spaced. */
#define RGIMU_HDR      20
#define RGIMU_ROW_TS   8
#define RGIMU_ROW      (RGIMU_ROW_TS + 14)
#define IIO_BUF_LEN    8192        /* samples; the camera bring-up starves this
                                    * loop for seconds and 512 (2 s @240 Hz) lost
                                    * half of them (bench 11-26) */
/* The IIO kfifo is one contiguous allocation (32 B a sample). With the
 * memory fragmented the kernel refuses 8192 samples (256 KiB, "page
 * allocation failure: order:6") and the buffer comes up delivering
 * nothing; take what fits, the largest first. */
static int wsysfs(const char *path, const char *file, const char *val);

static const unsigned short iio_buf_lens[] = { IIO_BUF_LEN, 2048, 512, 256 };

static int src_enable_buffer(const char *base)
{
	char len[8];

	for (size_t i = 0; i < sizeof(iio_buf_lens) / sizeof(iio_buf_lens[0]); i++) {
		snprintf(len, sizeof(len), "%u", iio_buf_lens[i]);
		if (wsysfs(base, "buffer/length", len))
			continue;
		if (wsysfs(base, "buffer/enable", "1") == 0) {
			if (i)
				fprintf(stderr, "sensord: %s: IIO buffer %u samples, no room for %u\n",
					base, iio_buf_lens[i], IIO_BUF_LEN);
			return 0;
		}
	}
	return -1;
}
#define XSTR_(x) #x
#define XSTR(x) XSTR_(x)
#define SYNC_LOST_RATELIMIT_NS 1000000000ULL   /* 1/s */

_Static_assert(sizeof(struct rg_sync_hdr) == 20, "rg_sync_hdr must be 20B");
_Static_assert(offsetof(struct rg_sync_hdr, ts_device_ns) == 12,
	       "rg_sync_hdr layout");

/* one buffered IIO child device */
struct iio_src {
	int fd;                 /* /dev/iio:deviceN, O_RDONLY|O_NONBLOCK */
	struct uloop_fd ufd;
	struct stream_session *ss;   /* back pointer for read callbacks */
	int is_acc;                   /* accel child (vs gyro) */
	int scan_bytes;
	int ch_idx[7];          /* index of each channel we enable, -1 absent:
				 * 0..2 axes (anglvel for gyro src, accel for
				 * acc src), 3 temp, 4 timestamp */
	int ch_off[5];          /* byte offset of idx<5 channels in the scan */
	int ts_off;             /* s64 offset in the scan, -1 absent */
	double ts_scale;        /* wall-ns per chip-ts-ns: this DSV16X stepping's
				 * timestamp engine ticks ~21us, not the driver's
				 * assumed 25us (measured x1.1885/x1.1795 per chip,
				 * EVT2 bench), so chip ts is rescaled per source at
				 * session start (src_calibrate_ts) */
	int ts_calibrated;      /* ts_scale measured (else 1.0 fallback) */
	/* combined-device mode: our lsm6dsv exposes ONE buffer whose scan
	 * carries accel xyz + gyro xyz (+ soft timestamp) per record */
	int comb;
	int comb_off[6];       /* byte offsets: accel xyz, gyro xyz */
	/* anchor one-pole filter: per-batch re-anchoring alone injects the
	 * read-arrival jitter into every 4th timestamp; the anchor instead
	 * PREDICTS from the previous batch (chip delta x ts_scale) and takes
	 * only 25% of the observed arrival error — bounded drift, far less
	 * jitter. */
	uint64_t anchor_wall, anchor_chip;
	int anchor_init;
};

/* Per-source sample queue: the two IIO children deliver in watermark
 * batches (16 @480Hz ≈ 33 ms apart), so per-sample timestamp windows
 * mispair. Lockstep join instead: each arrival queues; whenever BOTH
 * queues hold samples, pair head-to-head — batch-to-batch alignment
 * falls out naturally at full ODR. */
#define SRC_Q 64

struct sample {
	int16_t v[3];
	int16_t temp;
	uint64_t ts;
};

struct src_q {
	struct sample s[SRC_Q];
	unsigned head, count;
	unsigned dropped;   /* pushed out by one-sided overflow */
};

static void q_push(struct src_q *q, const struct sample *sm)
{
	if (q->count == SRC_Q) {
		q->head = (q->head + 1) % SRC_Q;
		q->count--;
		q->dropped++;
	}
	q->s[(q->head + q->count) % SRC_Q] = *sm;
	q->count++;
}

static struct sample q_pop(struct src_q *q)
{
	struct sample out = q->s[q->head];
	q->head = (q->head + 1) % SRC_Q;
	q->count--;
	return out;
}

static void emit_record(struct stream_session *ss,
			const int16_t row[7], uint64_t ts_ns);
static void client_lost_check(struct stream_session *ss);
int stream_stop(int session_id, uint64_t *delivered);

struct stream_session {
	int active;
	int session_id;
	int imu;
	int odr;
	struct rg_ring ring;
	struct detect_state det;
	struct iio_src acc, gyro;
	struct src_q q_acc, q_gyro;
	int uds_fd, client_fd;
	int client_lost;          /* the attached client went away */
	struct uloop_fd uds_ufd;
	struct uloop_timeout dur_to;
	uint64_t delivered;
	uint32_t seq;
	char sock_path[64];
	/* .rgimu file sink: one block per second of rows (or per odr rows) */
	int rec_fd;
	int rec_error;
	int rec_failed;              /* the file is gone: end the session */
	int rec_rows;
	unsigned char rec_blk[RGIMU_HDR + RGIMU_ROW * ODR_MAX_HZ];
	uint64_t rec_ts;
	uint32_t rec_seq;
	uint32_t rec_total_rows;
	uint32_t rec_blocks;
	long long rec_bytes;
	char rec_path[160];
	struct uloop_timeout rec_to;
};

/* ── .rgimu v1 writer ─────────────────────────────────────────── */

static uint16_t crc16_table[256];

static void crc16_init(void)
{
	for (int i = 0; i < 256; i++) {
		uint16_t c = (uint16_t)i << 8;
		for (int k = 0; k < 8; k++)
			c = (uint16_t)((c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1);
		crc16_table[i] = c;
	}
}

/* CRC-16/CCITT-FALSE over the block header except its crc field and the
 * rows (the value binascii.crc_hqx(data, 0xFFFF) gives for the same bytes) */
static uint16_t rgimu_crc(const unsigned char *blk, int rows)
{
	uint16_t c = 0xFFFF;
	int n = RGIMU_HDR + rows * RGIMU_ROW;

	for (int i = 0; i < n; i++) {
		if (i >= RGIMU_HDR - 2 && i < RGIMU_HDR)
			continue;
		c = (uint16_t)((c << 8) ^ crc16_table[((c >> 8) ^ blk[i]) & 0xFF]);
	}
	return c;
}

static void rec_flush(struct stream_session *ss)
{
	if (ss->rec_fd < 0 || !ss->rec_rows)
		return;
	int n = RGIMU_HDR + ss->rec_rows * RGIMU_ROW;
	uint32_t seq = ++ss->rec_seq;
	uint16_t stream = RG_STREAM_IMU, rows = (uint16_t)ss->rec_rows, crc;

	memset(ss->rec_blk, 0, RGIMU_HDR);
	ss->rec_blk[0] = RG_MAGIC;
	ss->rec_blk[1] = 1;
	memcpy(ss->rec_blk + 2, &stream, 2);
	memcpy(ss->rec_blk + 4, &seq, 4);
	memcpy(ss->rec_blk + 8, &ss->rec_ts, 8);       /* the first row's time */
	memcpy(ss->rec_blk + 16, &rows, 2);
	crc = rgimu_crc(ss->rec_blk, ss->rec_rows);
	memcpy(ss->rec_blk + RGIMU_HDR - 2, &crc, 2);
	if (write(ss->rec_fd, ss->rec_blk, n) != n) {
		fprintf(stderr, "sensord: IMU%d rgimu write failed: %s\n", ss->imu,
			strerror(errno));
		ss->rec_error = errno ? errno : EIO;
		close(ss->rec_fd);
		ss->rec_fd = -1;
		ss->rec_failed = 1;
	} else {
		ss->rec_bytes += n;
	}
	ss->rec_total_rows += ss->rec_rows;
	ss->rec_blocks++;
	ss->rec_rows = 0;
}

static void rec_put(struct stream_session *ss, const int16_t row[7], uint64_t ts_ns)
{
	if (ss->rec_fd < 0)
		return;
	unsigned char *p = ss->rec_blk + RGIMU_HDR + ss->rec_rows * RGIMU_ROW;

	if (!ss->rec_rows)
		ss->rec_ts = ts_ns;
	memcpy(p, &ts_ns, RGIMU_ROW_TS);
	memcpy(p + RGIMU_ROW_TS, row, 14);
	ss->rec_rows++;
	if (ss->rec_rows >= ss->odr)
		rec_flush(ss);
}

static void rec_tick(struct uloop_timeout *to)
{
	struct stream_session *ss =
		container_of(to, struct stream_session, rec_to);
	uint64_t delivered;

	rec_flush(ss);
	if (!ss->active)
		return;
	if (ss->rec_failed) {          /* no sample may come to end it */
		stream_stop(ss->session_id, &delivered);
		return;
	}
	uloop_timeout_set(to, 1000);
}

static struct stream_session S[MAX_IMUS];   /* one lease per IMU */
static int next_session_id;

/* ── sysfs plumbing ──────────────────────────────────────────── */

static int wsysfs(const char *path, const char *file, const char *val)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s", path, file);
	FILE *f = fopen(p, "w");
	if (!f)
		return -1;
	fprintf(f, "%s", val);
	return fclose(f) ? -1 : 0;     /* a refused write only shows here */
}

/* ODR of one scan kind ("accel", "anglvel"): the IIO core names the
 * attribute per kind when a device carries both; plain
 * sampling_frequency is the older layout. Writing the plain name on this
 * driver silently did nothing (the chips ran 240 Hz for every request,
 * bench 11-26). */
static int set_odr(const char *base, const char *kind, int odr)
{
	char file[64], val[16];

	snprintf(val, sizeof(val), "%d", odr);
	snprintf(file, sizeof(file), "in_%s_sampling_frequency", kind);
	if (wsysfs(base, file, val) == 0)
		return 0;
	return wsysfs(base, "sampling_frequency", val);
}

static int rsysfs_int(const char *path, const char *file, int *out)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s", path, file);
	FILE *f = fopen(p, "r");
	if (!f)
		return -1;
	int v = -1;
	if (fscanf(f, "%d", &v) != 1)
		v = -1;
	fclose(f);
	*out = v;
	return v < 0 ? -1 : 0;
}

/* parse a device's scan layout: which channels exist, at which index.
 * kind: "anglvel" (gyro src) or "accel" (acc src). */
static int src_layout(struct iio_src *s, const char *base, const char *kind)
{
	char file[64];
	int idx, ts_idx = -1, temp_idx = -1;

	for (int i = 0; i < 3; i++) {
		snprintf(file, sizeof(file),
			 "scan_elements/in_%s_%c_index", kind, 'x' + i);
		if (rsysfs_int(base, file, &idx))
			idx = -1;
		s->ch_idx[i] = idx;
	}
	if (rsysfs_int(base, "scan_elements/in_temp_index", &temp_idx))
		temp_idx = -1;
	s->ch_idx[3] = temp_idx;
	if (rsysfs_int(base, "scan_elements/in_timestamp_index", &ts_idx))
		ts_idx = -1;
	s->ch_idx[4] = ts_idx;

	if (s->ch_idx[0] < 0 || s->ch_idx[1] < 0 || s->ch_idx[2] < 0)
		return -1;   /* an axis channel is missing — do not guess */

	/* compute byte offsets from indices with natural alignment:
	 * channels sorted by index; s16 channels align to 2, ts s64 to 8 */
	struct ch { int idx; int size; } chans[5];
	int n = 0;
	for (int i = 0; i < 4; i++)
		if (s->ch_idx[i] >= 0) {
			chans[n].idx = s->ch_idx[i];
			chans[n].size = 2;
			n++;
		}
	if (ts_idx >= 0) {
		chans[n].idx = ts_idx;
		chans[n].size = 8;
		n++;
	}
	/* insertion sort by index (n <= 5) */
	for (int i = 1; i < n; i++) {
		struct ch key = chans[i];
		int j = i - 1;
		while (j >= 0 && chans[j].idx > key.idx) {
			chans[j + 1] = chans[j];
			j--;
		}
		chans[j + 1] = key;
	}
	int off = 0;
	for (int i = 0; i < n; i++) {
		off = (off + chans[i].size - 1) & ~(chans[i].size - 1);
		if (chans[i].size == 8)
			s->ts_off = off;
		else
			s->ch_off[chans[i].idx] = off;
		off += chans[i].size;
	}
	/* kernel 6.6 removed buffer/scan_size from sysfs — the scan size is
	 * the aligned sum of the enabled channels (verified on EVT2) */
	s->scan_bytes = off;
	return 0;
}

/* The kfifo keeps whatever it holds across enable cycles (kfifo_buf.c
 * resets nothing), so a session would begin with samples from before it:
 * read until empty. Only a few ms of fresh data go with them. */
static void src_drain(int fd)
{
	unsigned char junk[16384];

	while (read(fd, junk, sizeof(junk)) > 0)
		;
}

static int src_enable(struct iio_src *s, const char *base, const char *kind,
		      int odr, const char *dev)
{
	char file[64];

	/* ODR first: one per child, shared on the chip (7.5..960 Hz) */
	set_odr(base, kind, odr);

	/* layout FIRST: src_layout computes scan_bytes from the indices
	 * (kernel 6.6 dropped buffer/scan_size) */
	if (src_layout(s, base, kind))
		return -1;

	for (int i = 0; i < 3; i++) {
		snprintf(file, sizeof(file),
			 "scan_elements/in_%s_%c_en", kind, 'x' + i);
		if (wsysfs(base, file, "1"))
			return -1;
	}
	if (s->ch_idx[3] >= 0)
		wsysfs(base, "scan_elements/in_temp_en", "1");
	if (s->ch_idx[4] >= 0)
		wsysfs(base, "scan_elements/in_timestamp_en", "1");

	/* watermark 4: bounded batching latency (~8 ms @480 Hz) — the device
	 * feeds embodied-AI control loops, where sensor latency eats the
	 * budget; 16 (33 ms) was too coarse. Power cost is acceptable. */
	wsysfs(base, "buffer/watermark", "4");
	if (src_enable_buffer(base))
		return -1;

	char devpath[64];
	snprintf(devpath, sizeof(devpath), "/dev/%s", dev);
	s->fd = open(devpath, O_RDONLY | O_NONBLOCK);
	if (s->fd < 0)
		return -1;
	src_drain(s->fd);
	return 0;
}

static void src_disable(struct iio_src *s, const char *base)
{
	if (s->ufd.registered)
		uloop_fd_delete(&s->ufd);
	if (s->fd >= 0) {
		close(s->fd);
		s->fd = -1;
	}
	if (base[0]) {
		wsysfs(base, "buffer/enable", "0");
		/* combined mode armed the DRDY trigger at start; leaving it
		 * bound pins the lsm6dsv module (rmmod EAGAIN) forever */
		if (s->comb)
			wsysfs(base, "trigger/current_trigger", "\n");
	}
	memset(s, 0, sizeof(*s));
	s->fd = -1;
	s->ts_off = -1;
}

/* ── combined single-device mode ─────────────────────────────── */

static int rd16(const unsigned char *p)
{
	int16_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static uint64_t rd64(const unsigned char *p)
{
	int64_t v;
	memcpy(&v, p, sizeof(v));
	return (uint64_t)v;
}

static int src_layout_combined(struct iio_src *s, const char *base)
{
	int ch_idx[7], ch_off[7];
	int n = 0, ts_idx = -1;

	for (int g = 0; g < 2; g++) {
		const char *kind = g ? "anglvel" : "accel";
		for (int i = 0; i < 3; i++) {
			char file[64];
			int idx = -1;
			snprintf(file, sizeof(file),
				 "scan_elements/in_%s_%c_index", kind, 'x' + i);
			if (rsysfs_int(base, file, &idx) || idx < 0)
				return -1;
			ch_idx[n] = idx;
			ch_off[n] = -1;
			n++;
		}
	}
	{
		int idx = -1;
		if (rsysfs_int(base, "scan_elements/in_timestamp_index", &idx) == 0 &&
		    idx >= 0)
			ts_idx = idx;
	}
	/* insertion sort by scan index */
	for (int i = 1; i < n; i++) {
		int key = ch_idx[i], key_off = ch_off[i];
		int j = i - 1;
		while (j >= 0 && ch_idx[j] > key) {
			ch_idx[j + 1] = ch_idx[j];
			ch_off[j + 1] = ch_off[j];
			j--;
		}
		ch_idx[j + 1] = key;
		ch_off[j + 1] = key_off;
	}
	int off = 0;
	for (int i = 0; i < n; i++) {
		off = (off + 1) & ~1;
		ch_off[i] = off;
		off += 2;
	}
	if (ts_idx >= 0) {
		off = (off + 7) & ~7;
		s->ts_off = off;
		off += 8;
	} else {
		s->ts_off = -1;
	}
	s->scan_bytes = off;
	/* map offsets back to accel xyz (ch 0..2) / gyro xyz (ch 3..5) */
	for (int i = 0; i < 6; i++)
		s->comb_off[i] = ch_off[i];
	return 0;
}

static int src_enable_combined(struct iio_src *s, const char *base, int odr,
			       const char *dev)
{
	char odr_s[16], file[64];

	/* both kinds share the chip's ODR: set them alike or one of them
	 * repeats samples at the other's rate */
	if (set_odr(base, "accel", odr) || set_odr(base, "anglvel", odr))
		fprintf(stderr, "sensord: cannot set the ODR to %d Hz\n", odr);
	/* the buffer is driven by the INT1 DRDY irq: if the debug knob left
	 * it gated, the session would "succeed" and deliver zero samples */
	wsysfs(base, "int_enable", "1");
	if (src_layout_combined(s, base))
		return -1;
	for (int g = 0; g < 2; g++) {
		const char *kind = g ? "anglvel" : "accel";
		for (int i = 0; i < 3; i++) {
			snprintf(file, sizeof(file),
				 "scan_elements/in_%s_%c_en", kind, 'x' + i);
			if (wsysfs(base, file, "1"))
				return -1;
		}
	}
	wsysfs(base, "scan_elements/in_timestamp_en", "1");
	wsysfs(base, "buffer/watermark", "4");

	/* bind the driver's DRDY trigger: devm_iio_triggered_buffer leaves
	 * current_trigger empty; without it the buffer never sweeps
	 * (board-verified: manual bind + dd produces scans). The driver
	 * names it "<name>-devN" with N == the iio device number. */
	{
		int devno = -1;
		char trig[48], tpath[160];

		if (sscanf(dev, "iio:device%d", &devno) == 1 && devno >= 0) {
			snprintf(trig, sizeof(trig), "lsm6dsv-dev%d", devno);
			snprintf(tpath, sizeof(tpath),
				 "%s/trigger/current_trigger", base);
			FILE *f = fopen(tpath, "w");
			if (!f)
				return -1;
			fprintf(f, "%s", trig);
			fclose(f);
		}
	}

	if (src_enable_buffer(base))
		return -1;

	char devpath[64];
	snprintf(devpath, sizeof(devpath), "/dev/%s", dev);
	s->fd = open(devpath, O_RDONLY | O_NONBLOCK);
	if (s->fd < 0)
		return -1;
	src_drain(s->fd);
	s->comb = 1;
	return 0;
}

static void combined_read_cb(struct uloop_fd *ufd, unsigned int events)
{
	struct iio_src *s = container_of(ufd, struct iio_src, ufd);
	struct stream_session *ss = s->ss;
	char buf[16384];
	ssize_t n = read(s->fd, buf, sizeof(buf));

	if (n <= 0)
		return;
	for (ssize_t off = 0; off + s->scan_bytes <= n; off += s->scan_bytes) {
		const unsigned char *rec = (unsigned char *)buf + off;
		int16_t row[7] = {
			rd16(rec + s->comb_off[3]),
			rd16(rec + s->comb_off[4]),
			rd16(rec + s->comb_off[5]),
			rd16(rec + s->comb_off[0]),
			rd16(rec + s->comb_off[1]),
			rd16(rec + s->comb_off[2]),
			0   /* no temp channel in the combined scan */
		};
		uint64_t ts = s->ts_off >= 0 ? rd64(rec + s->ts_off) : 0;

		/* soft (irq-arrival) timestamps are already true boottime ns:
		 * no chip-engine rescale in combined mode */
		emit_record(ss, row, ts);
	}
	client_lost_check(ss);
}

/* ── chip-timestamp scale calibration + correction ───────────── */

static uint64_t boottime_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_BOOTTIME, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}

/* Measure ts_scale for one source (fd + layout already set up): batches
 * arrive every (watermark x period); each batch's NEWEST sample precedes
 * its read() return by a near-constant drain latency, so
 * (W_last - W_first) / (C_last - C_first) across two arrivals isolates
 * the chip-engine scale regardless of that latency. */
static int src_calibrate_ts(struct iio_src *s)
{
	char buf[16384];
	uint64_t w_first = 0, w_last = 0, c_first = 0, c_last = 0;
	int batches = 0;
	struct pollfd pfd = { .fd = s->fd, .events = POLLIN };
	uint64_t t0 = boottime_ns();

	s->ts_scale = 1.0;
	s->ts_calibrated = 0;
	s->anchor_init = 0;
	while (boottime_ns() - t0 < 2000000000ULL) {
		poll(&pfd, 1, 100);
		ssize_t n = read(s->fd, buf, sizeof(buf));
		if (n <= 0)
			continue;
		ssize_t last = -1;
		for (ssize_t off = 0; off + s->scan_bytes <= n; off += s->scan_bytes)
			last = off;
		if (last < 0 || s->ts_off < 0)
			continue;
		uint64_t c = *(const uint64_t *)(buf + last + s->ts_off);
		if (!c)
			continue;          /* timestamp channel absent/garbage */
		uint64_t w = boottime_ns();
		if (batches++ == 0)
			continue;           /* first arrival lags by buffer start-up:
						 * exclude it from the span */
		if (batches == 2) {
			w_first = w;
			c_first = c;
		}
		w_last = w;
		c_last = c;
		if (batches >= 8 && c_last - c_first >= 200000000ULL)
			break;
	}
	if (batches < 3 || c_last <= c_first || c_last - c_first < 100000000ULL)
		return -1;
	double scale = (double)(w_last - w_first) / (double)(c_last - c_first);
	/* sane engine range: the measurement is a ratio of clocks; anything
	 * outside [0.5, 2.0] means the batches were not sample-paced */
	if (scale < 0.5 || scale > 2.0)
		return -1;
	s->ts_scale = scale;
	s->ts_calibrated = 1;
	return 0;
}

/* Per-batch re-anchoring: every arrival stores (newest chip ts, wall
 * boottime) so ts_corr = W_anchor - (C_anchor - ts) * ts_scale. Long-term
 * drift cannot accumulate — the chip clock only spaces samples within a
 * batch; each batch is pinned to the arrival wall clock. */
struct iio_src_anchor {
	uint64_t wall;
	uint64_t chip;
};

#define TS_ANCHOR_BETA 4          /* observed error taken as 1/4 */

static uint64_t src_correct_ts(const struct iio_src *s, uint64_t chip_ts,
			       const struct iio_src_anchor *a)
{
	if (chip_ts >= a->chip)
		return a->wall;           /* newest sample of the batch */
	uint64_t back = a->chip - chip_ts;
	return a->wall - (uint64_t)(back * s->ts_scale + 0.5);
}

/* update the filtered anchor for an arriving batch: predict from the
 * previous anchor via the chip delta, then absorb 1/BETA of the
 * observed arrival-time error. */
static void src_anchor_update(struct iio_src *s, uint64_t wall,
			      uint64_t chip)
{
	if (!s->anchor_init) {
		s->anchor_wall = wall;
		s->anchor_chip = chip;
		s->anchor_init = 1;
		return;
	}
	uint64_t d_chip = chip - s->anchor_chip;   /* chip ts is monotonic */
	uint64_t pred = s->anchor_wall + (uint64_t)(d_chip * s->ts_scale + 0.5);
	/* wall runs CLOCK_BOOTTIME: pred may drift behind/ahead the true
	 * arrival; blend toward the observation */
	int64_t err = (int64_t)(wall - pred);
	s->anchor_wall = pred + err / TS_ANCHOR_BETA;
	s->anchor_chip = chip;
}

/* ── session plumbing ────────────────────────────────────────── */

static void session_close_client(struct stream_session *ss)
{
	if (ss->client_fd >= 0) {
		close(ss->client_fd);
		ss->client_fd = -1;
	}
}

/* A lease lives as long as its consumer: once a client has attached and
 * then gone away (crash, restart, evicted for falling behind) the stream
 * stops by itself — nobody is left to call sensor.stream.stop, and a
 * leaked lease would block that IMU's next start. Deferred to the end of
 * the read callback: the teardown resets the sources it loops on. */
static void client_lost_check(struct stream_session *ss)
{
	uint64_t delivered;

	if (!ss->active)
		return;
	if (ss->rec_failed) {          /* the file sink died under us */
		uint64_t delivered;

		stream_stop(ss->session_id, &delivered);
		return;
	}
	if (!ss->client_lost)
		return;
	ss->client_lost = 0;
	fprintf(stderr, "sensord: IMU%d stream client lost, lease released\n",
		ss->imu);
	stream_stop(ss->session_id, &delivered);
}

static void write_record(struct stream_session *ss, const int16_t row[7],
			 uint64_t ts_ns)
{
	uint8_t pkt[sizeof(struct rg_sync_hdr) + 14];
	struct rg_sync_hdr *h = (struct rg_sync_hdr *)pkt;

	memset(pkt, 0, sizeof(pkt));
	h->magic = RG_MAGIC;
	h->version = 1;
	h->stream_id = RG_STREAM_IMU;
	h->seq = ++ss->seq;
	h->frame_index = 0xFFFFFFFF;   /* unassigned until camerad XVS */
	h->ts_device_ns = ts_ns;
	/* row is already {gx,gy,gz,ax,ay,az,temp} in native (LE) order */
	memcpy(pkt + sizeof(*h), row, 14);

	if (ss->client_fd >= 0) {
		if (write(ss->client_fd, pkt, sizeof(pkt)) == (ssize_t)sizeof(pkt))
			ss->delivered++;
		else {
			session_close_client(ss);   /* slow/dead reader */
			ss->client_lost = 1;
		}
	}
}

static int flush_row_cb(const int16_t row[7], uint64_t ts, void *priv)
{
	struct stream_session *ss = priv;
	write_record(ss, row, ts);
	return 1;
}

static void uds_accept_cb(struct uloop_fd *ufd, unsigned int events)
{
	struct stream_session *ss =
		container_of(ufd, struct stream_session, uds_ufd);
	int fd = accept(ss->uds_fd, NULL, NULL);
	if (fd < 0)
		return;
	session_close_client(ss);      /* one consumer at a time */
	ss->client_fd = fd;
	/* late joiner: replay the ring backlog, then live delivery */
	rg_ring_foreach(&ss->ring, flush_row_cb, ss);
	client_lost_check(ss);
}

static void emit_record(struct stream_session *ss, const int16_t row[7],
			uint64_t ts_ns)
{
	rec_put(ss, row, ts_ns);
	/* detectors see chip-scaled values in g */
	detect_feed(&ss->det, row, imus[ss->imu].accel_scale, ts_ns);

	if (rg_ring_push(&ss->ring, row, ts_ns) &&
	    ts_ns - ss->ring.last_overflow_evt_ns > SYNC_LOST_RATELIMIT_NS) {
		ss->ring.last_overflow_evt_ns = ts_ns;
		blob_buf_init(&evt_b, 0);
		blobmsg_add_u32(&evt_b, "id", ss->imu);
		blobmsg_add_string(&evt_b, "reason", "ring-overflow");
		ubus_send_event(ctx, "sensor.sync.lost", evt_b.head);
	}

	write_record(ss, row, ts_ns);
}

/* lockstep join: pair queue heads while both sides hold samples; the
 * record timestamp is the (later) accel sample's. */
static void try_merge(struct stream_session *ss)
{
	while (ss->q_acc.count && ss->q_gyro.count) {
		struct sample a = q_pop(&ss->q_acc);
		struct sample g = q_pop(&ss->q_gyro);
		int16_t row[7] = {
			g.v[0], g.v[1], g.v[2],
			a.v[0], a.v[1], a.v[2],
			a.temp
		};
		uint64_t ts = a.ts > g.ts ? a.ts : g.ts;
		emit_record(ss, row, ts);
	}
}

static void src_read_cb(struct uloop_fd *ufd, unsigned int events)
{
	struct iio_src *s = container_of(ufd, struct iio_src, ufd);
	struct stream_session *ss = s->ss;
	char buf[16384];
	ssize_t n = read(s->fd, buf, sizeof(buf));
	if (n <= 0)
		return;

	/* pass 1: parse scans, find the batch's newest chip ts */
	struct iio_src_anchor a = { .wall = 0, .chip = 0 };
	for (ssize_t off = 0; off + s->scan_bytes <= n; off += s->scan_bytes) {
		if (s->ts_off >= 0) {
			uint64_t c = *(const uint64_t *)(buf + off + s->ts_off);
			if (c > a.chip)
				a.chip = c;
		}
	}
	if (a.chip) {
		src_anchor_update(s, boottime_ns(), a.chip);
		a.wall = s->anchor_wall;
		a.chip = s->anchor_chip;
	}
	/* pass 2: build samples with wall-clock-anchored timestamps */
	for (ssize_t off = 0; off + s->scan_bytes <= n; off += s->scan_bytes) {
		const char *scan = buf + off;
		struct sample p;
		for (int i = 0; i < 3; i++)
			p.v[i] = *(const int16_t *)(scan + s->ch_off[s->ch_idx[i]]);
		p.temp = s->ch_idx[3] >= 0
			? *(const int16_t *)(scan + s->ch_off[s->ch_idx[3]]) : 0;
		uint64_t c = s->ts_off >= 0
			? *(const uint64_t *)(scan + s->ts_off) : 0;
		if (!c || !a.chip) {
			p.ts = a.wall;    /* no chip ts: batch arrival time */
		} else {
			p.ts = src_correct_ts(s, c, &a);
		}
		q_push(s->is_acc ? &ss->q_acc : &ss->q_gyro, &p);
	}
	try_merge(ss);
	client_lost_check(ss);
}

static void duration_cb(struct uloop_timeout *to)
{
	struct stream_session *ss =
		container_of(to, struct stream_session, dur_to);
	uint64_t delivered;
	stream_stop(ss->session_id, &delivered);
}

static void session_teardown(struct stream_session *ss)
{
	if (ss->dur_to.pending)
		uloop_timeout_cancel(&ss->dur_to);
	src_disable(&ss->acc, imus[ss->imu].accel_path);
	src_disable(&ss->gyro, imus[ss->imu].gyro_path);
	session_close_client(ss);
	if (ss->uds_ufd.registered)
		uloop_fd_delete(&ss->uds_ufd);
	if (ss->uds_fd >= 0) {
		close(ss->uds_fd);
		ss->uds_fd = -1;
	}
	unlink(ss->sock_path);
	if (ss->rec_to.pending)
		uloop_timeout_cancel(&ss->rec_to);
	if (ss->rec_fd >= 0) {
		rec_flush(ss);
		fsync(ss->rec_fd);
		close(ss->rec_fd);
		ss->rec_fd = -1;
	}
	ss->active = 0;
}

/* ── public API ──────────────────────────────────────────────── */

int stream_active(void)
{
	for (int i = 0; i < MAX_IMUS; i++)
		if (S[i].active)
			return 1;
	return 0;
}

/* An instance that died without unwinding (kill -9, oom) leaves the IIO
 * buffers enabled: the sensors keep filling them (8192 samples = 36 s at
 * 240 Hz) and the next session starts with that backlog. Off again at boot. */
void stream_boot_reset(void)
{
	for (int i = 0; i < MAX_IMUS; i++) {
		if (!imus[i].present)
			continue;
		wsysfs(imus[i].accel_path, "buffer/enable", "0");
		if (strcmp(imus[i].accel_path, imus[i].gyro_path))
			wsysfs(imus[i].gyro_path, "buffer/enable", "0");
		wsysfs(imus[i].accel_path, "trigger/current_trigger", "\n");
	}
}

/* sources on, lease taken; the caller then attaches a live client socket
 * or the .rgimu file sink */
static int session_open(int imu, int odr_hz, struct stream_session *ss)
{
	memset(ss, 0, sizeof(*ss));
	ss->acc.fd = ss->gyro.fd = ss->uds_fd = ss->client_fd = -1;
	ss->rec_fd = -1;
	ss->acc.ts_off = ss->gyro.ts_off = -1;
	ss->active = 1;
	ss->session_id = ++next_session_id;
	ss->imu = imu;
	ss->odr = odr_hz;
	rg_ring_init(&ss->ring);
	memset(&ss->q_acc, 0, sizeof(ss->q_acc));
	memset(&ss->q_gyro, 0, sizeof(ss->q_gyro));
	detect_init(&ss->det, imu);
	snprintf(ss->sock_path, sizeof(ss->sock_path),
		 "/var/regoggles/sensor-stream-%d.sock", ss->session_id);

	int combined = imus[imu].accel_dev[0] && imus[imu].gyro_dev[0] &&
		       strcmp(imus[imu].accel_dev, imus[imu].gyro_dev) == 0;

	if (combined) {
		if (src_enable_combined(&ss->acc, imus[imu].accel_path, odr_hz,
					imus[imu].accel_dev)) {
			fprintf(stderr,
				"sensord: combined buffering unavailable on IMU%d\n",
				imu);
			session_teardown(ss);
			return UBUS_STATUS_NOT_SUPPORTED;
		}
		ss->acc.ts_scale = 1.0;
	} else if (src_enable(&ss->acc, imus[imu].accel_path, "accel", odr_hz,
		       imus[imu].accel_dev) ||
	    src_enable(&ss->gyro, imus[imu].gyro_path, "anglvel", odr_hz,
		       imus[imu].gyro_dev)) {
		fprintf(stderr, "sensord: IIO buffering unavailable on IMU%d\n",
			imu);
		session_teardown(ss);
		return UBUS_STATUS_NOT_SUPPORTED;
	}
	/* Rescale the chip ts engine (runs ~19% fast on this stepping) before
	 * any sample reaches a client; the calibration reads also absorb the
	 * first-read FIFO gap. */
	int acc_ok, gyro_ok;
	if (combined) {
		acc_ok = gyro_ok = 1;   /* soft ts: no chip-engine rescale */
	} else {
		acc_ok = src_calibrate_ts(&ss->acc) == 0;
		gyro_ok = src_calibrate_ts(&ss->gyro) == 0;
	}
	fprintf(stderr,
		"sensord: IMU%d ts_scale acc=%.4f%s gyro=%.4f%s\n", imu,
		ss->acc.ts_scale, acc_ok ? "" : " (fallback)",
		ss->gyro.ts_scale, gyro_ok ? "" : " (fallback)");

	ss->acc.ss = ss;
	ss->acc.is_acc = 1;
	ss->acc.ufd.cb = combined ? combined_read_cb : src_read_cb;
	ss->acc.ufd.fd = ss->acc.fd;
	uloop_fd_add(&ss->acc.ufd, ULOOP_READ);
	if (!combined) {
		ss->gyro.ss = ss;
		ss->gyro.is_acc = 0;
		ss->gyro.ufd.cb = src_read_cb;
		ss->gyro.ufd.fd = ss->gyro.fd;
		uloop_fd_add(&ss->gyro.ufd, ULOOP_READ);
	}
	return 0;
}

/* live stream: the session's UDS endpoint (one consumer at a time) */
int stream_start(int imu, int odr_hz, int duration_s, struct blob_buf *reply)
{
	struct stream_session *ss = &S[imu];

	iio_refresh();
	if (imu < 0 || imu >= MAX_IMUS || !imus[imu].present)
		return UBUS_STATUS_NOT_FOUND;
	if (odr_hz < 1 || odr_hz > ODR_MAX_HZ)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (duration_s < 0)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (ss->active)
		return UBUS_STATUS_NO_DATA;             /* this IMU is already leased: a state conflict (409) */
	if (imu_wait_ready(imu))
		return UBUS_STATUS_NO_DATA;             /* still re-initializing after a slot power cycle */

	int ret = session_open(imu, odr_hz, ss);
	if (ret)
		return ret;

	ss->uds_fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	if (ss->uds_fd < 0) {
		session_teardown(ss);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	strncpy(sa.sun_path, ss->sock_path, sizeof(sa.sun_path) - 1);
	unlink(ss->sock_path);
	if (bind(ss->uds_fd, (struct sockaddr *)&sa, sizeof(sa)) ||
	    listen(ss->uds_fd, 1)) {
		session_teardown(ss);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	ss->uds_ufd.cb = uds_accept_cb;
	ss->uds_ufd.fd = ss->uds_fd;
	uloop_fd_add(&ss->uds_ufd, ULOOP_READ);
	if (duration_s > 0) {
		ss->dur_to.cb = duration_cb;
		uloop_timeout_set(&ss->dur_to, duration_s * 1000);
	}

	blobmsg_add_u32(reply, "session_id", ss->session_id);
	blobmsg_add_string(reply, "uds_path", ss->sock_path);
	void *c = blobmsg_open_table(reply, "ts_calibration");
	blobmsg_add_double(reply, "accel_scale", ss->acc.ts_scale);
	blobmsg_add_u8(reply, "accel_calibrated", ss->acc.ts_calibrated);
	blobmsg_add_double(reply, "gyro_scale", ss->gyro.ts_scale);
	blobmsg_add_u8(reply, "gyro_calibrated", ss->gyro.ts_calibrated);
	blobmsg_close_table(reply, c);
	void *t = blobmsg_open_table(reply, "sample_fmt");
	blobmsg_add_string(reply, "gyro", "s16le[3]");
	blobmsg_add_string(reply, "accel", "s16le[3]");
	blobmsg_add_string(reply, "temp", "s16le");
	blobmsg_close_table(reply, t);
	return 0;
}

int record_start(int imu, int odr_hz, const char *dir, struct blob_buf *reply)
{
	struct stream_session *ss = &S[imu];
	struct stat st;

	iio_refresh();
	if (imu < 0 || imu >= MAX_IMUS || !imus[imu].present)
		return UBUS_STATUS_NOT_FOUND;
	if (odr_hz < 1 || odr_hz > ODR_MAX_HZ || !dir)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (ss->active)
		return UBUS_STATUS_NO_DATA;             /* this IMU is already leased: a state conflict (409) */
	if (stat(dir, &st) || !S_ISDIR(st.st_mode))
		return UBUS_STATUS_NOT_FOUND;          /* the session dir must exist */
	if (imu_wait_ready(imu))
		return UBUS_STATUS_NO_DATA;             /* still re-initializing after a slot power cycle */

	crc16_init();
	int ret = session_open(imu, odr_hz, ss);
	if (ret)
		return ret;
	/* session_open resets the slot: the file comes after it, and a failed
	 * open gives the lease straight back */
	snprintf(ss->rec_path, sizeof(ss->rec_path), "%s/imu%d.rgimu", dir, imu);
	ss->rec_fd = open(ss->rec_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (ss->rec_fd < 0) {
		fprintf(stderr, "sensord: cannot write %s: %s\n", ss->rec_path,
			strerror(errno));
		session_teardown(ss);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	ss->rec_to.cb = rec_tick;
	uloop_timeout_set(&ss->rec_to, 1000);
	blobmsg_add_u32(reply, "session_id", ss->session_id);
	blobmsg_add_string(reply, "file", ss->rec_path + strlen(dir) + 1);
	blobmsg_add_u32(reply, "odr_hz", odr_hz);
	blobmsg_add_string(reply, "format", "rgimu1");
	return 0;
}

static void rec_reply(struct stream_session *ss, struct blob_buf *reply)
{
	char *file = strrchr(ss->rec_path, '/');

	blobmsg_add_string(reply, "file", file ? file + 1 : ss->rec_path);
	blobmsg_add_u32(reply, "odr_hz", ss->odr);
	blobmsg_add_u32(reply, "rows", ss->rec_total_rows);
	blobmsg_add_u32(reply, "blocks", ss->rec_blocks);
	blobmsg_add_u64(reply, "bytes", (uint64_t)ss->rec_bytes);
	blobmsg_add_string(reply, "format", "rgimu1");
	if (ss->rec_error)
		blobmsg_add_string(reply, "error", strerror(ss->rec_error));
}

int record_stop(int imu, struct blob_buf *reply)
{
	if (imu < 0 || imu >= MAX_IMUS)
		return UBUS_STATUS_INVALID_ARGUMENT;
	struct stream_session *ss = &S[imu];

	if (!ss->active || !ss->rec_path[0])
		return UBUS_STATUS_NOT_FOUND;
	/* keep the counters: teardown seals the last block */
	session_teardown(ss);
	rec_reply(ss, reply);
	return 0;
}

int record_status(struct blob_buf *reply)
{
	void *arr = blobmsg_open_array(reply, "recordings");

	for (int i = 0; i < MAX_IMUS; i++) {
		struct stream_session *ss = &S[i];

		if (!ss->active || !ss->rec_path[0])
			continue;
		void *t = blobmsg_open_table(reply, NULL);
		blobmsg_add_u32(reply, "id", i);
		rec_reply(ss, reply);
		blobmsg_close_table(reply, t);
	}
	blobmsg_close_array(reply, arr);
	return 0;
}

int stream_stop(int session_id, uint64_t *delivered)
{
	for (int i = 0; i < MAX_IMUS; i++) {
		if (S[i].active && S[i].session_id == session_id) {
			*delivered = S[i].delivered;
			session_teardown(&S[i]);
			return 0;
		}
	}
	return UBUS_STATUS_NOT_FOUND;
}

void stream_stop_imu(int imu, const char *reason)
{
	for (int i = 0; i < MAX_IMUS; i++) {
		if (!S[i].active || S[i].imu != imu)
			continue;
		fprintf(stderr, "sensord: IMU%d stream ended (%s)\n", i, reason);
		session_teardown(&S[i]);
	}
}

void stream_stop_all(const char *reason)
{
	for (int i = 0; i < MAX_IMUS; i++) {
		if (!S[i].active)
			continue;
		fprintf(stderr, "sensord: IMU%d stream ended (%s)\n", i, reason);
		session_teardown(&S[i]);
	}
}

void stream_shutdown_all(void)
{
	for (int i = 0; i < MAX_IMUS; i++)
		if (S[i].active)
			session_teardown(&S[i]);
}
