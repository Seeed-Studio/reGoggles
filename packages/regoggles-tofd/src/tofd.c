/* tofd — reGoggles ToF service (VL53L9CX on the VIN pipeline, /dev/video4).
 * Registers ubus object regoggles.tof:
 *   tof.status / tof.start {hz, sample_hz} / tof.stop
 *   tof.record.start {dir, arrays} / tof.record.stop / tof.record.status
 * Events: tof.state {state, hz, reason} and tof.samples (per-frame summary,
 * throttled to sample_hz). The latest frame lands in FRAME_FILE (header +
 * u16 arrays, little-endian); the gateway serves it as /v1/tof/frame.bin.
 *
 * The stream runs in a forked child that owns the video node: the vendor
 * VIN driver releases the queue cleanly only on process exit (an in-process
 * STREAMOFF + REQBUFS(0) + close leaves the node EBUSY), so tof.stop asks the
 * child to exit and nothing ever signals it. Parent and child talk over a
 * socketpair (SOCK_SEQPACKET): parent → 'S' stop, 'R' record start (path +
 * arrays), 'r' record stop, 'O' orientation (flip byte); child → 'U' up, 'F'
 * summary per frame, 'D' record closed. EOF on either side ends the child, so a dead tofd cannot wedge the
 * node. Frame records: .rgtof v1 (REC_HDR header + [frame header + arrays]).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <poll.h>
#include <limits.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <linux/videodev2.h>
#include <linux/media.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <regoggles_version.h>

#define NODE         "/dev/video4"
#define RUN_DIR      "/tmp/regoggles-tof"
#define FRAME_FILE   RUN_DIR "/frame.bin"
#define PERIOD_SYSFS "/sys/module/vl53l9_mipi/parameters/tof_frame_period"
#define WQ_DRV_DIR   "/sys/bus/serial/drivers/wq7036"

#define ZW 54
#define ZH 42
#define NZONES (ZW * ZH)
/* zone orientation (tof.flip.set): the VL53L9 has no mirror register, so the
 * zone grid is re-indexed here — bit0 mirror (x), bit1 flip (y) */
#define TOF_FLIP_H 1
#define TOF_FLIP_V 2
#define ZB    (NZONES * 2)              /* one u16 array, bytes */
/* Table 12 RAW8: the arrays follow each other in the payload — depth at 0,
 * amplitude at ZB, ambient at 2*ZB (the DSS array at 3*ZB is cut off by the
 * 148x112 payload and is not used). */
#define OFF_DEPTH 0
#define OFF_AMP   ZB
#define OFF_AMB   (2 * ZB)
#define W   100
#define H   148
#define NBUF 4
#define FRAME_BYTES_MAX (192 * 1024)
#define NO_RETURN_MM 30
#define HZ_MIN 1
#define HZ_MAX 60
#define SAMPLE_HZ_DEFAULT 5
#define START_WAIT_MS 3000
#define STOP_WAIT_MS 2000

#define ARR_DEPTH 1
#define ARR_AMP   2
#define ARR_AMB   4

/* latest-frame file: header, then depth[ZW*ZH], amplitude, ambient */
#define FRAME_MAGIC   0x46544752U       /* "RGTF" */
#define FRAME_VERSION 1
#define FRAME_HDR     32
/* .rgtof v1 */
#define REC_MAGIC     0x46544F52U       /* "ROTF" */
#define REC_VERSION   1
#define REC_HDR       32
#define REC_FRAME_HDR 32

struct frame_hdr {
	uint32_t magic;
	uint16_t version;
	uint16_t header_bytes;
	uint16_t zw;
	uint16_t zh;
	uint16_t arrays;        /* bitmask ARR_* */
	uint16_t flags;
	uint32_t seq;
	uint32_t reserved;
	uint64_t ts_ns;         /* CLOCK_MONOTONIC, DQBUF time */
};

struct rec_hdr {
	uint32_t magic;
	uint16_t version;
	uint16_t header_bytes;
	uint16_t zw;
	uint16_t zh;
	uint16_t arrays;
	uint16_t hz;            /* nominal */
	uint32_t frames;        /* 0: counts live in the per-frame records */
	uint32_t reserved;
	uint64_t start_ts_ns;
};

struct rec_frame_hdr {
	uint32_t magic;         /* FRAME_MAGIC */
	uint32_t bytes;         /* whole record incl. this header */
	uint32_t seq;
	uint16_t arrays;
	uint16_t flags;
	uint64_t ts_ns;
	uint32_t crc;           /* crc16 over the record, this field zero */
	uint32_t reserved;
};

/* parent → child */
struct msg_rec {
	uint8_t type;           /* 'R' */
	uint16_t arrays;
	char path[PATH_MAX];
};

/* child → parent */
struct msg_frame {
	uint8_t type;           /* 'F' */
	uint32_t seq;
	uint32_t min_mm;
	uint32_t sum_mm;
	uint32_t valid;
	uint16_t min_x;
	uint16_t min_y;
	uint16_t flags;
	uint64_t ts_ns;
	uint32_t rec_frames;
	uint64_t rec_bytes;
	uint8_t rec_open;
};

/* parent → child: zone orientation ('O'), bit0 = mirror x, bit1 = flip y */
struct msg_orient {
	uint8_t type;
	uint8_t flip;
};

struct msg_done {
	uint8_t type;           /* 'D' */
	uint32_t frames;
	uint64_t bytes;
	char path[PATH_MAX];
};

struct ubus_context *ctx;
static struct blob_buf b;
static struct blob_buf evt_b;

enum state { ST_IDLE, ST_STARTING, ST_STREAMING, ST_STOPPING };

static const char *state_name(enum state s)
{
	switch (s) {
	case ST_IDLE: return "idle";
	case ST_STARTING: return "starting";
	case ST_STREAMING: return "streaming";
	default: return "stopping";
	}
}

static enum state state;
static pid_t child;
static int chan = -1;
static struct uloop_fd fd_watch;
static struct uloop_timeout sample_timer;
static struct uloop_timeout watch_timer;
static struct uloop_timeout recover_timer;
static int wedge_retries;            /* power-cycle recoveries used by this stream */
static int recovering;
static int hz = 30;
static int sample_hz = SAMPLE_HZ_DEFAULT;
static uint32_t frames;
static uint64_t start_ms, last_frame_ms;
static double fps;
static struct msg_frame last;
static int stream_by_record;        /* record.start started the stream */

static struct {
	int active;
	int arrays;
	char path[PATH_MAX];
	uint32_t frames;
	uint64_t bytes;
} rec;

/* ── helpers ─────────────────────────────────────────────────────── */

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static int node_present(void)
{
	return access(NODE, F_OK) == 0;
}

/* The ToF module sits on extension slot 2 of the companion: its "modules"
 * sysfs line (a live CTRL query) tells whether the module is plugged.
 * 0 absent 1 present_off 2 present_on 3 gpio_fault; -1 = no answer, then
 * the video node alone decides. */
static int module_status(void)
{
	DIR *d = opendir(WQ_DRV_DIR);
	struct dirent *ent;
	int st = -1;

	if (!d)
		return -1;
	while (st < 0 && (ent = readdir(d))) {
		char p[320];
		FILE *f;
		unsigned s2;

		if (ent->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s/modules", WQ_DRV_DIR, ent->d_name);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (fscanf(f, "count=%*u slot1=%*u flags1=0x%*x slot2=%u", &s2) == 1)
			st = (int)s2;
		fclose(f);
	}
	closedir(d);
	return st;
}

/* The ToF shares slot 2 with the IO extension module (its seat is on that
 * board). The video node is what says a ToF answered — sysd has it
 * registered after it probed the module — and the slot must not be
 * absent. */
static int tof_present(void)
{
	int st = module_status();

	return node_present() && (st < 0 || st != 0);
}

static int write_sysfs(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, val, strlen(val));
	close(fd);
	return n == (ssize_t)strlen(val) ? 0 : -1;
}

static int read_sysfs_int(const char *path)
{
	FILE *f = fopen(path, "r");
	int v = -1;
	if (!f)
		return -1;
	if (fscanf(f, "%d", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}

static uint16_t crc16(const unsigned char *p, size_t n)
{
	uint16_t crc = 0xFFFF;
	for (size_t i = 0; i < n; i++) {
		crc ^= (uint16_t)p[i] << 8;
		for (int k = 0; k < 8; k++)
			crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
	}
	return crc;
}

static void put16(unsigned char *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

static int send_all(int fd, const void *buf, size_t n)
{
	return send(fd, buf, n, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1;
}

/* ── child: frame handling ───────────────────────────────────────── */

static struct {
	int fd;
	int arrays;
	char path[PATH_MAX];
	uint32_t frames;
	uint64_t bytes;
} crec = { .fd = -1 };           /* child's record state; -1 = no record */

static int record_open(const struct msg_rec *m)
{
	unsigned char hdr[REC_HDR];
	if (crec.fd >= 0)
		return -1;
	int fd = open(m->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		fprintf(stderr, "tofd[%d]: cannot write %s: %s\n", getpid(), m->path,
			strerror(errno));
		return -1;
	}
	memset(hdr, 0, sizeof(hdr));
	put32(hdr, REC_MAGIC);
	put16(hdr + 4, REC_VERSION);
	put16(hdr + 6, REC_HDR);
	put16(hdr + 8, ZW);
	put16(hdr + 10, ZH);
	put16(hdr + 12, m->arrays);
	put16(hdr + 14, (uint16_t)hz);
	put64(hdr + 24, now_ns());
	if (write(fd, hdr, REC_HDR) != REC_HDR) {
		close(fd);
		return -1;
	}
	crec.fd = fd;
	crec.arrays = m->arrays;
	snprintf(crec.path, sizeof(crec.path), "%s", m->path);
	crec.frames = 0;
	crec.bytes = REC_HDR;
	return 0;
}

static void record_close(struct msg_done *d)
{
	memset(d, 0, sizeof(*d));
	d->type = 'D';
	d->frames = crec.frames;
	d->bytes = crec.bytes;
	snprintf(d->path, sizeof(d->path), "%s", crec.path);
	if (crec.fd >= 0)
		close(crec.fd);
	crec.fd = -1;
}

static int tof_flip;                 /* TOF_FLIP_H | TOF_FLIP_V, child copy */
static uint16_t zmap[NZONES];        /* oriented zone i ← sensor zone zmap[i] */

static void zmap_build(int flip)
{
	for (int y = 0; y < ZH; y++) {
		int sy = (flip & TOF_FLIP_V) ? ZH - 1 - y : y;

		for (int x = 0; x < ZW; x++) {
			int sx = (flip & TOF_FLIP_H) ? ZW - 1 - x : x;

			zmap[y * ZW + x] = (uint16_t)(sy * ZW + sx);
		}
	}
}

/* Parse one payload: latest-frame file, record file, summary. */
static void handle_frame(const unsigned char *buf, size_t len, uint32_t seq,
			struct msg_frame *f)
{
	static unsigned char out[FRAME_HDR + 3 * ZB];
	static unsigned char recblk[REC_FRAME_HDR + 3 * ZB];
	const unsigned char *depth = buf + OFF_DEPTH;
	const unsigned char *amp = buf + OFF_AMP;
	const unsigned char *amb = buf + OFF_AMB;
	static uint16_t oriented[3 * NZONES];
	int have = len >= OFF_AMB + ZB ? 3 : (len >= OFF_AMP + ZB ? 2 : (len >= ZB ? 1 : 0));

	if (tof_flip && have) {
		/* the arrays re-indexed into the configured orientation; summary,
		 * frame.bin and the record all see the oriented grid */
		static uint16_t *ob[3];
		const unsigned char *src[3] = { depth, amp, amb };
		int a;

		ob[0] = oriented; ob[1] = oriented + NZONES; ob[2] = oriented + 2 * NZONES;
		for (a = 0; a < have; a++) {
			const unsigned char *in = src[a];
			uint16_t *out = ob[a];

			for (int i = 0; i < NZONES; i++) {
				uint16_t v;

				memcpy(&v, in + 2 * zmap[i], 2);
				out[i] = v;
			}
		}
		depth = (const unsigned char *)ob[0];
		amp = (const unsigned char *)ob[1];
		amb = (const unsigned char *)ob[2];
	}
	uint64_t ts = now_ns();
	uint32_t min_mm = 0, sum = 0, valid = 0;
	unsigned min_x = 0, min_y = 0;

	memset(f, 0, sizeof(*f));
	f->type = 'F';
	f->seq = seq;
	f->ts_ns = ts;
	f->rec_open = crec.fd >= 0;
	f->rec_frames = crec.frames;
	f->rec_bytes = crec.bytes;
	if (!have) {
		f->flags = 1;             /* short frame */
		return;
	}
	for (int i = 0; i < NZONES; i++) {
		uint16_t raw;
		memcpy(&raw, depth + 2 * i, 2);
		uint16_t mm = raw & 0x7FFF;   /* bit15 = context flag, not validity */
		if (mm < NO_RETURN_MM)
			continue;
		valid++;
		sum += mm;
		if (!min_mm || mm < min_mm) {
			min_mm = mm;
			min_x = i % ZW;
			min_y = i / ZW;
		}
	}
	f->min_mm = min_mm;
	f->sum_mm = sum;
	f->valid = valid;
	f->min_x = (uint16_t)min_x;
	f->min_y = (uint16_t)min_y;

	/* latest frame: atomic replace, a reader never sees a half-written one */
	int arrays = ARR_DEPTH | (have > 1 ? ARR_AMP : 0) | (have > 2 ? ARR_AMB : 0);
	size_t n = FRAME_HDR;
	memset(out, 0, FRAME_HDR);
	put32(out, FRAME_MAGIC);
	put16(out + 4, FRAME_VERSION);
	put16(out + 6, FRAME_HDR);
	put16(out + 8, ZW);
	put16(out + 10, ZH);
	put16(out + 12, (uint16_t)arrays);
	put32(out + 16, seq);
	put64(out + 24, ts);
	memcpy(out + n, depth, ZB);
	n += ZB;
	if (have > 1) {
		memcpy(out + n, amp, ZB);
		n += ZB;
	}
	if (have > 2) {
		memcpy(out + n, amb, ZB);
		n += ZB;
	}
	char tmp[] = FRAME_FILE ".tmp";
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		if (write(fd, out, n) == (ssize_t)n)
			rename(tmp, FRAME_FILE);
		close(fd);
	}

	if (crec.fd >= 0) {
		int na = 1 + !!(crec.arrays & ARR_AMP) + !!(crec.arrays & ARR_AMB);
		size_t body = REC_FRAME_HDR + (size_t)na * ZB;
		memset(recblk, 0, REC_FRAME_HDR);
		put32(recblk, FRAME_MAGIC);
		put32(recblk + 4, (uint32_t)body);
		put32(recblk + 8, seq);
		put16(recblk + 12, (uint16_t)crec.arrays);
		put64(recblk + 16, ts);
		unsigned char *p = recblk + REC_FRAME_HDR;
		memcpy(p, depth, ZB);
		if (crec.arrays & ARR_AMP)
			memcpy(p + ZB, amp, ZB);
		if (crec.arrays & ARR_AMB)
			memcpy(p + 2 * ZB, amb, ZB);
		/* crc over the whole record with its own field still zero */
	put32(recblk + 24, crc16(recblk, body));
		if (write(crec.fd, recblk, body) == (ssize_t)body) {
			crec.frames++;
			crec.bytes += body;
		} else {
			fprintf(stderr, "tofd[%d]: record write failed: %s\n", getpid(),
				strerror(errno));
			struct msg_done d;
			record_close(&d);
			send_all(chan, &d, sizeof(d));
		}
	}
	f->rec_open = crec.fd >= 0;
	f->rec_frames = crec.frames;
	f->rec_bytes = crec.bytes;
}

static int stream_loop(int fd, int chanfd)
{
	struct v4l2_format fmt;
	struct v4l2_requestbuffers req;
	struct v4l2_buffer vb;
	struct v4l2_plane planes[NBUF][1];
	unsigned char *maps[NBUF];
	size_t map_len[NBUF];
	static unsigned char copy[FRAME_BYTES_MAX];
	uint32_t seq = 0;
	int stop = 0, rc = -1;
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	int input = 0;

	if (xioctl(fd, VIDIOC_S_INPUT, &input) < 0)
		fprintf(stderr, "tofd[%d]: S_INPUT: %s (ignored)\n", getpid(), strerror(errno));
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = type;
	fmt.fmt.pix_mp.width = W;
	fmt.fmt.pix_mp.height = H;
	/* BA81 (raw 8-bit): GREY sends the ISP4 pass-through down the YUV road
	 * and every frame is lost ("input lines 0", bench 2026-12-01) */
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_SBGGR8;
	fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
	fmt.fmt.pix_mp.num_planes = 1;
	if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
		fprintf(stderr, "tofd[%d]: S_FMT: %s\n", getpid(), strerror(errno));
		return -1;
	}
	memset(&req, 0, sizeof(req));
	req.type = type;
	req.memory = V4L2_MEMORY_MMAP;
	req.count = NBUF;
	if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
		fprintf(stderr, "tofd[%d]: REQBUFS: %s\n", getpid(), strerror(errno));
		return -1;
	}
	for (int i = 0; i < NBUF; i++) {
		maps[i] = MAP_FAILED;
		map_len[i] = 0;
	}
	for (int i = 0; i < NBUF && i < (int)req.count; i++) {
		memset(&vb, 0, sizeof(vb));
		vb.type = type;
		vb.memory = V4L2_MEMORY_MMAP;
		vb.index = i;
		vb.m.planes = planes[i];
		vb.length = 1;
		if (xioctl(fd, VIDIOC_QUERYBUF, &vb) < 0) {
			fprintf(stderr, "tofd[%d]: QUERYBUF: %s\n", getpid(), strerror(errno));
			goto out;
		}
		map_len[i] = planes[i][0].length;
		maps[i] = mmap(NULL, map_len[i], PROT_READ, MAP_SHARED, fd,
			       planes[i][0].m.mem_offset);
		if (maps[i] == MAP_FAILED) {
			fprintf(stderr, "tofd[%d]: mmap: %s\n", getpid(), strerror(errno));
			goto out;
		}
		if (xioctl(fd, VIDIOC_QBUF, &vb) < 0) {
			fprintf(stderr, "tofd[%d]: QBUF: %s\n", getpid(), strerror(errno));
			goto out;
		}
	}
	if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) {
		fprintf(stderr, "tofd[%d]: STREAMON: %s\n", getpid(), strerror(errno));
		goto out;
	}
	if (send_all(chanfd, "U", 1) != 0)
		goto out;

	while (!stop) {
		struct pollfd pf[2] = { { .fd = fd, .events = POLLIN },
					{ .fd = chanfd, .events = POLLIN } };
		int r = poll(pf, 2, 1000);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			/* control: 'S' stop, 'R' record start, 'r' record stop; EOF = parent gone */
			union {
				struct msg_rec m;
				struct msg_orient o;
				char c;
			} u;
			ssize_t n = recv(chanfd, &u, sizeof(u), MSG_DONTWAIT);
			if (n == 0)
				break;
			if (n == (ssize_t)sizeof(u.o) && u.o.type == 'O') {
				tof_flip = u.o.flip & (TOF_FLIP_H | TOF_FLIP_V);
				zmap_build(tof_flip);
				continue;
			}
			if (n == (ssize_t)sizeof(u.m) && u.m.type == 'R') {
				if (record_open(&u.m) != 0) {
					struct msg_done d;
					record_close(&d);
					send_all(chanfd, &d, sizeof(d));
				}
			} else if (n == 1 && u.c == 'r') {
				struct msg_done d;
				record_close(&d);
				send_all(chanfd, &d, sizeof(d));
			} else if (n == 1 && u.c == 'S') {
				stop = 1;
			} else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
				break;
			}
			if (!(pf[0].revents & POLLIN))
				continue;
		}
		memset(&vb, 0, sizeof(vb));
		vb.type = type;
		vb.memory = V4L2_MEMORY_MMAP;
		vb.m.planes = planes[0];
		vb.length = 1;
		if (xioctl(fd, VIDIOC_DQBUF, &vb) < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "tofd[%d]: DQBUF: %s\n", getpid(), strerror(errno));
			break;
		}
		/* copy out and return the buffer before any parsing or file I/O:
		 * holding it starves the 4-buffer queue */
		size_t len = planes[0][0].bytesused;
		if (len > FRAME_BYTES_MAX)
			len = FRAME_BYTES_MAX;
		memcpy(copy, maps[vb.index], len);
		if (xioctl(fd, VIDIOC_QBUF, &vb) < 0)
			break;
		struct msg_frame f;
		handle_frame(copy, len, seq++, &f);
		if (send_all(chanfd, &f, sizeof(f)) != 0)
			break;              /* parent gone: exit releases the node */
	}
	rc = 0;
out:
	if (xioctl(fd, VIDIOC_STREAMOFF, &type) < 0)
		fprintf(stderr, "tofd[%d]: STREAMOFF: %s\n", getpid(), strerror(errno));
	memset(&req, 0, sizeof(req));
	req.type = type;
	req.memory = V4L2_MEMORY_MMAP;
	req.count = 0;
	xioctl(fd, VIDIOC_REQBUFS, &req);
	for (int i = 0; i < NBUF; i++)
		if (maps[i] != MAP_FAILED)
			munmap(maps[i], map_len[i]);
	close(fd);
	/* the process exit is what releases the node in the vendor driver */
	return rc;
}

static void streamer_child(int chanfd)
{
	int fd = open(NODE, O_RDWR);

	zmap_build(tof_flip);   /* inherits the parent's setting at fork */
	if (fd < 0) {
		fprintf(stderr, "tofd[%d]: open %s: %s\n", getpid(), NODE, strerror(errno));
		_exit(1);
	}
	int rc = stream_loop(fd, chanfd);
	close(chanfd);
	_exit(rc ? 1 : 0);
}

/* ── parent: supervision, events ─────────────────────────────────── */

static void publish_state(const char *reason)
{
	blobmsg_buf_init(&evt_b);
	blobmsg_add_string(&evt_b, "state", state_name(state));
	blobmsg_add_u32(&evt_b, "hz", hz);
	blobmsg_add_string(&evt_b, "reason", reason);
	ubus_send_event(ctx, "tof.state", evt_b.head);
}

static void publish_sample(const struct msg_frame *f)
{
	blobmsg_buf_init(&evt_b);
	blobmsg_add_u64(&evt_b, "ts_ns", f->ts_ns);
	blobmsg_add_u32(&evt_b, "seq", f->seq);
	blobmsg_add_u32(&evt_b, "min_mm", f->min_mm);
	blobmsg_add_u32(&evt_b, "min_x", f->min_x);
	blobmsg_add_u32(&evt_b, "min_y", f->min_y);
	blobmsg_add_u32(&evt_b, "valid_pct", f->valid * 100 / NZONES);
	blobmsg_add_u32(&evt_b, "mean_mm", f->valid ? f->sum_mm / f->valid : 0);
	ubus_send_event(ctx, "tof.samples", evt_b.head);
}

static void sample_tick(struct uloop_timeout *t)
{
	if (state != ST_STREAMING)
		return;
	publish_sample(&last);
	uloop_timeout_set(t, 1000 / (sample_hz > 0 ? sample_hz : 1));
}

/* while streaming: the module pulled (or its slot switched off) ends the
 * stream instead of leaving "streaming" with no frames; only a positive
 * "absent"/"off" answer from the companion counts, a failed query never does */
static void child_gone(const char *reason);
static int stream_start(void);
static int slot_rail(const char *action);

static void watch_tick(struct uloop_timeout *t)
{
	int st;

	if (state != ST_STREAMING)
		return;
	st = module_status();
	if (st == 0 || st == 1) {
		child_gone(st == 0 ? "module-removed" : "module-power-off");
		return;
	}
	/* The chip keeps its state across V881 reboots while its rail stays
	 * on, and its frame counter can be frozen for good ("stream on"
	 * accepted, no frame); the driver's XSHUT pulse does not clear it,
	 * a module power cycle does (bench 12-04). No frame for 3 s: cycle
	 * the rail once and start again; a record is not retried — it ends
	 * with the reason. */
	if (now_ms() - (frames ? last_frame_ms : start_ms) > 3000) {
		child_gone(frames ? "stalled" : "no-frames");
		if (!rec.active && !stream_by_record && wedge_retries == 0) {
			wedge_retries = 1;
			recovering = 1;
			fprintf(stderr, "tofd: no frame 3 s after start, power-cycling the module\n");
			slot_rail("off");
			uloop_timeout_set(&recover_timer, 1000);
		}
		return;
	}
	uloop_timeout_set(t, 1000);
}

/* sysd owns the slot rails: off, then (a second later) back to auto */
static void slot_power_cb(struct ubus_request *r, int type, struct blob_attr *msg)
{
	(void)r; (void)type; (void)msg;
}

static int slot_rail(const char *action)
{
	struct blob_buf q = { 0 };
	uint32_t id;
	int st = ubus_lookup_id(ctx, "regoggles.system", &id);

	if (st != UBUS_STATUS_OK)
		return -1;
	blob_buf_init(&q, 0);
	blobmsg_add_u32(&q, "slot", 2);
	blobmsg_add_string(&q, "action", action);
	ubus_invoke(ctx, id, "sys.module.power", q.head, slot_power_cb, NULL, 1000);
	blob_buf_free(&q);
	return 0;
}

static void recover_cb(struct uloop_timeout *t)
{
	(void)t;
	if (!recovering)
		return;
	if (wedge_retries == 1) {       /* the rail went off: back on, then wait */
		wedge_retries = 2;
		slot_rail("auto");
		uloop_timeout_set(&recover_timer, 2000);
		return;
	}
	if (state != ST_IDLE) {         /* a new stream was started meanwhile */
		recovering = 0;
		wedge_retries = 0;
		return;
	}
	fprintf(stderr, "tofd: module power-cycled, starting the stream again\n");
	stream_start();
	recovering = 0;               /* the restart keeps wedge_retries: no second cycle */
}

static void child_gone(const char *reason)
{
	int status = 0;
	if (chan >= 0) {
		uloop_fd_delete(&fd_watch);
		close(chan);
		chan = -1;
	}
	if (child > 0) {
		/* the channel is closed: a child between frames exits at once.
		 * One stuck in DQBUF — the chip lost power with a frame in
		 * flight — would never return: wait STOP_WAIT_MS, then kill */
		uint64_t deadline = now_ms() + STOP_WAIT_MS;

		while (waitpid(child, &status, WNOHANG) == 0) {
			if (now_ms() >= deadline) {
				kill(child, SIGKILL);
				waitpid(child, &status, 0);
				break;
			}
			usleep(20000);
		}
		if (WIFEXITED(status) && WEXITSTATUS(status) != 0 && strcmp(reason, "stopped"))
			fprintf(stderr, "tofd: streamer exit %d (%s)\n", WEXITSTATUS(status), reason);
		child = 0;
	}
	uloop_timeout_cancel(&sample_timer);
	uloop_timeout_cancel(&watch_timer);
	unlink(FRAME_FILE);
	if (rec.active) {
		rec.active = 0;
		stream_by_record = 0;
	}
	state = ST_IDLE;
	publish_state(reason);
}

static void child_read(struct uloop_fd *u, unsigned int events)
{
	union {
		struct msg_frame f;
		struct msg_done d;
		char c;
	} m;

	for (;;) {
		ssize_t n = recv(u->fd, &m, sizeof(m), MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return;
			child_gone("streamer-exited");
			return;
		}
		if (n == 0) {
			child_gone(state == ST_STOPPING ? "stopped" : "streamer-exited");
			return;
		}
		if (n == 1 && m.c == 'U') {
			if (state == ST_STARTING) {
				state = ST_STREAMING;
				start_ms = last_frame_ms = now_ms();
				frames = 0;
				fps = 0;
				memset(&last, 0, sizeof(last));
				publish_state("started");
				uloop_timeout_set(&sample_timer, 1000 / (sample_hz > 0 ? sample_hz : 1));
			}
			continue;
		}
		if (n == (ssize_t)sizeof(m.d) && m.d.type == 'D') {
			if (rec.active) {
				rec.active = 0;
				rec.frames = m.d.frames;
				rec.bytes = m.d.bytes;
			}
			continue;
		}
		if (n == (ssize_t)sizeof(m.f) && m.f.type == 'F') {
			frames++;
			uint64_t now = now_ms();
			if (last_frame_ms && now > last_frame_ms) {
				double d = 1000.0 / (double)(now - last_frame_ms);
				fps = fps ? fps * 0.9 + d * 0.1 : d;
			}
			last_frame_ms = now;
			last = m.f;
			rec.frames = m.f.rec_frames;
			rec.bytes = m.f.rec_bytes;
			if (!m.f.rec_open && rec.active)
				rec.active = 0;
			continue;
		}
	}
}

/* camera-2 shares the MIPI lane (TMUX): ask camerad before claiming it.
 * libubus polls its own socket for the reply (<=300 ms), the event loop is
 * not re-entered — but another tof.start can be dispatched meanwhile, hence
 * `claiming`. 1 = camera-2 has the lane (or camerad did not answer),
 * 0 = free. */
enum { CS_CAMS, CS_RECORD, __CS_MAX };
static const struct blobmsg_policy cam_status_policy[] = {
	[CS_CAMS]   = { .name = "cams",   .type = BLOBMSG_TYPE_ARRAY },
	[CS_RECORD] = { .name = "record", .type = BLOBMSG_TYPE_TABLE },
};
enum { CC_ID, CC_MAIN, __CC_MAX };
static const struct blobmsg_policy cam_policy[] = {
	[CC_ID]   = { .name = "id",   .type = BLOBMSG_TYPE_INT32 },
	[CC_MAIN] = { .name = "main", .type = BLOBMSG_TYPE_TABLE },
};
enum { CR_CAMS, __CR_MAX };
static const struct blobmsg_policy cam_rec_policy[] = {
	[CR_CAMS] = { .name = "cams", .type = BLOBMSG_TYPE_INT32 },
};

static void cam2_cb(struct ubus_request *r, int type, struct blob_attr *msg)
{
	int *busy = r->priv;
	struct blob_attr *tb[__CS_MAX], *cur;
	int rem = 0;

	*busy = 0;
	if (!msg)
		return;
	blobmsg_parse(cam_status_policy, __CS_MAX, tb, blobmsg_data(msg), blobmsg_len(msg));
	if (tb[CS_RECORD]) {
		struct blob_attr *rb[__CR_MAX] = { 0 };
		blobmsg_parse(cam_rec_policy, __CR_MAX, rb, blobmsg_data(tb[CS_RECORD]),
			      blobmsg_data_len(tb[CS_RECORD]));
		if (rb[CR_CAMS] && (blobmsg_get_u32(rb[CR_CAMS]) & 2))
			*busy = 1;
	}
	if (!*busy && tb[CS_CAMS])
		blobmsg_for_each_attr(cur, tb[CS_CAMS], rem) {
			struct blob_attr *cb[__CC_MAX] = { 0 };
			blobmsg_parse(cam_policy, __CC_MAX, cb, blobmsg_data(cur),
				      blobmsg_data_len(cur));
			if (cb[CC_ID] && blobmsg_get_u32(cb[CC_ID]) == 1 && cb[CC_MAIN])
				*busy = 1;
		}
}

static int claiming;

static int cam2_busy(void)
{
	struct blob_buf q = { 0 };
	uint32_t id;
	int busy = 1, st;

	st = ubus_lookup_id(ctx, "regoggles.camera", &id);
	if (st != UBUS_STATUS_OK)
		return st != UBUS_STATUS_NOT_FOUND;    /* no camerad = free; no answer = busy */
	blob_buf_init(&q, 0);
	ubus_invoke(ctx, id, "camera.status", q.head, cam2_cb, &busy, 300);
	blob_buf_free(&q);
	return busy;
}

/* Start the child and wait (bounded, blocking) for its "up": a start call
 * must answer with the real state. */
static void tof_ensure_media_link(void)
{
	int fd = open("/dev/media0", O_RDWR);
	if (fd < 0)
		return;
	__u32 src_id = 0, dst_id = 0, id = 0;
	for (;;) {
		struct media_entity_desc ed = { .id = id | MEDIA_ENT_ID_FLAG_NEXT };
		if (ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &ed) < 0)
			break;
		id = ed.id;
		if (!strcmp(ed.name, "vl53l9_mipi"))
			src_id = ed.id;
		else if (!strcmp(ed.name, "sunxi_mipi.1"))
			dst_id = ed.id;
	}
	if (src_id && dst_id) {
		struct media_link_desc ld;
		memset(&ld, 0, sizeof(ld));
		ld.source.entity = src_id;
		ld.source.flags = MEDIA_PAD_FL_SOURCE;
		ld.sink.entity = dst_id;
		ld.sink.flags = MEDIA_PAD_FL_SINK;
		ld.flags = MEDIA_LNK_FL_ENABLED;
		ioctl(fd, MEDIA_IOC_SETUP_LINK, &ld);
	}
	close(fd);
}

static int stream_start(void)
{
	int sv[2];
	char v[32];

	if (state != ST_IDLE || claiming)
		return UBUS_STATUS_NO_DATA;            /* 409: already streaming */
	claiming = 1;
	int lane_busy = cam2_busy();
	claiming = 0;
	if (lane_busy)
		return UBUS_STATUS_NO_DATA;            /* 409: camera-2 has the lane */
	if (!tof_present())
		return UBUS_STATUS_NOT_FOUND;        /* 404: no ToF module plugged */
	if (module_status() == 1)
		return UBUS_STATUS_NO_DATA;          /* 409: module power off (sys.module.power) */
	tof_ensure_media_link();
	snprintf(v, sizeof(v), "%d", 1000000 / hz);
	if (write_sysfs(PERIOD_SYSFS, v) != 0)
		return UBUS_STATUS_NOT_FOUND;
	mkdir(RUN_DIR, 0755);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) < 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	child = fork();
	if (child < 0) {
		close(sv[0]);
		close(sv[1]);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	if (child == 0) {
		close(sv[0]);
		streamer_child(sv[1]);
		_exit(1);
	}
	close(sv[1]);
	chan = sv[0];
	fcntl(chan, F_SETFL, O_NONBLOCK);
	state = ST_STARTING;
	/* bounded wait for 'U' */
	uint64_t deadline = now_ms() + START_WAIT_MS;
	char c = 0;
	for (;;) {
		struct pollfd pf = { .fd = chan, .events = POLLIN };
		int r = poll(&pf, 1, (int)(deadline > now_ms() ? deadline - now_ms() : 0));
		if (r <= 0)
			break;
		ssize_t n = recv(chan, &c, 1, MSG_DONTWAIT);
		if (n == 1)
			break;
		if (n == 0)
			break;
	}
	if (c != 'U') {
		child_gone("start-failed");
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	if (!recovering)
		wedge_retries = 0;
	fd_watch.cb = child_read;
	fd_watch.fd = chan;
	uloop_fd_add(&fd_watch, ULOOP_READ);
	state = ST_STREAMING;
	start_ms = last_frame_ms = now_ms();
	frames = 0;
	fps = 0;
	memset(&last, 0, sizeof(last));
	publish_state("started");
	if (sample_hz > 0)
		uloop_timeout_set(&sample_timer, 1000 / sample_hz);
	uloop_timeout_set(&watch_timer, 1000);
	return 0;
}

static int stream_stop(void)
{
	/* the lane is free only once the child is gone: wait for its
	 * exit, bounded, so camera-2 can start right after the reply */
	uint64_t deadline;

	if (recovering) {              /* stopped between the power cycle and
				        * the restart: stay off */
		recovering = 0;
		uloop_timeout_cancel(&recover_timer);
		return 0;
	}

	if (state == ST_IDLE)
		return 0;
	if (chan < 0 || send_all(chan, "S", 1) != 0) {
		child_gone("stop-failed");
		return 0;
	}
	state = ST_STOPPING;
	uloop_timeout_cancel(&sample_timer);
	deadline = now_ms() + STOP_WAIT_MS;
	while (child > 0) {
		struct pollfd pf = { .fd = chan, .events = POLLIN };
		int r = poll(&pf, 1, (int)(deadline > now_ms() ? deadline - now_ms() : 0));
		if (r < 0 && errno == EINTR)
			continue;
		if (r > 0)
			child_read(&fd_watch, ULOOP_READ);   /* final frames + EOF */
		if (r <= 0 || state == ST_IDLE)
			break;
	}
	if (state != ST_IDLE) {
		kill(child, SIGKILL);
		child_gone("stop-failed");
	}
	return 0;
}

/* ── ubus methods ───────────────────────────────────────────────── */

enum { START_HZ, START_SAMPLE, __START_MAX };
static const struct blobmsg_policy start_policy[] = {
	[START_HZ]     = { .name = "hz",        .type = BLOBMSG_TYPE_INT32 },
	[START_SAMPLE] = { .name = "sample_hz", .type = BLOBMSG_TYPE_INT32 },
};

enum { REC_DIR, REC_ARRAYS, REC_HZ, __REC_MAX };
static const struct blobmsg_policy rec_policy[] = {
	[REC_DIR]    = { .name = "dir",    .type = BLOBMSG_TYPE_STRING },
	[REC_ARRAYS] = { .name = "arrays", .type = BLOBMSG_TYPE_STRING },
	[REC_HZ]     = { .name = "hz",     .type = BLOBMSG_TYPE_INT32 },
};

static void status_fill(struct blob_buf *bb)
{
	int period = read_sysfs_int(PERIOD_SYSFS);

	blobmsg_add_u8(bb, "present", tof_present());
	blobmsg_add_u8(bb, "hflip", (tof_flip & TOF_FLIP_H) != 0);
	blobmsg_add_u8(bb, "vflip", (tof_flip & TOF_FLIP_V) != 0);
	blobmsg_add_string(bb, "state", state_name(state));
	blobmsg_add_string(bb, "node", NODE);
	blobmsg_add_u32(bb, "hz", hz);
	if (period > 0)
		blobmsg_add_u32(bb, "frame_period_us", period);
	blobmsg_add_double(bb, "fps", fps);
	blobmsg_add_u32(bb, "frames", frames);
	blobmsg_add_u32(bb, "sample_hz", sample_hz);
	blobmsg_add_string(bb, "frame_file", FRAME_FILE);
	void *z = blobmsg_open_table(bb, "zones");
	blobmsg_add_u32(bb, "w", ZW);
	blobmsg_add_u32(bb, "h", ZH);
	blobmsg_add_u32(bb, "count", NZONES);
	blobmsg_add_string(bb, "unit", "mm");
	blobmsg_add_u32(bb, "no_return_below", NO_RETURN_MM);
	blobmsg_close_table(bb, z);
	void *l = blobmsg_open_table(bb, "last");
	blobmsg_add_u64(bb, "ts_ns", last.ts_ns);
	blobmsg_add_u32(bb, "seq", last.seq);
	blobmsg_add_u32(bb, "min_mm", last.min_mm);
	blobmsg_add_u32(bb, "min_x", last.min_x);
	blobmsg_add_u32(bb, "min_y", last.min_y);
	blobmsg_add_u32(bb, "valid_pct", last.valid * 100 / NZONES);
	blobmsg_add_u32(bb, "mean_mm", last.valid ? last.sum_mm / last.valid : 0);
	blobmsg_close_table(bb, l);
	void *r = blobmsg_open_table(bb, "record");
	blobmsg_add_u8(bb, "active", rec.active);
	blobmsg_add_u32(bb, "frames", rec.frames);
	blobmsg_add_u64(bb, "bytes", rec.bytes);
	if (rec.frames || rec.active)
		blobmsg_add_string(bb, "file", rec.path);
	blobmsg_close_table(bb, r);
}

static int tofd_status(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	blobmsg_buf_init(&b);
	status_fill(&b);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int tofd_start(struct ubus_context *c, struct ubus_object *obj,
		      struct ubus_request_data *req, const char *method,
		      struct blob_attr *msg)
{
	struct blob_attr *tb[__START_MAX];
	int rc;

	blobmsg_parse(start_policy, __START_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[START_HZ]) {
		int v = (int)blobmsg_get_u32(tb[START_HZ]);
		if (v < HZ_MIN || v > HZ_MAX)
			return UBUS_STATUS_INVALID_ARGUMENT;
		hz = v;
	}
	if (tb[START_SAMPLE]) {
		int v = (int)blobmsg_get_u32(tb[START_SAMPLE]);
		if (v < 0 || v > HZ_MAX)
			return UBUS_STATUS_INVALID_ARGUMENT;
		sample_hz = v;
	}
	rc = stream_start();
	if (rc)
		return rc;
	blobmsg_buf_init(&b);
	blobmsg_add_string(&b, "state", state_name(state));
	blobmsg_add_u32(&b, "hz", hz);
	blobmsg_add_u32(&b, "sample_hz", sample_hz);
	blobmsg_add_u32(&b, "frame_period_us", 1000000 / hz);
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { FLIP_H, FLIP_V, __FLIP_MAX };
static const struct blobmsg_policy flip_policy[] = {
	[FLIP_H] = { .name = "hflip", .type = BLOBMSG_TYPE_BOOL },
	[FLIP_V] = { .name = "vflip", .type = BLOBMSG_TYPE_BOOL },
};

/* tof.flip.set {hflip?, vflip?}: orient the zone grid (the sensor has no
 * mirror register). Applies to the running stream at once and to every later
 * one; RAM only (0/0 again after a reboot). */
static int tofd_flip_set(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__FLIP_MAX];
	struct msg_orient o = { .type = 'O' };

	blobmsg_parse(flip_policy, __FLIP_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[FLIP_H])
		tof_flip = (tof_flip & ~TOF_FLIP_H) | (blobmsg_get_bool(tb[FLIP_H]) ? TOF_FLIP_H : 0);
	if (tb[FLIP_V])
		tof_flip = (tof_flip & ~TOF_FLIP_V) | (blobmsg_get_bool(tb[FLIP_V]) ? TOF_FLIP_V : 0);
	o.flip = (uint8_t)tof_flip;
	if (state == ST_STREAMING && chan >= 0 && send_all(chan, &o, sizeof(o)) != 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "hflip", (tof_flip & TOF_FLIP_H) != 0);
	blobmsg_add_u8(&b, "vflip", (tof_flip & TOF_FLIP_V) != 0);
	return ubus_send_reply(c, req, b.head);
}

static int tofd_stop(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	int rc = stream_stop();
	if (rc)
		return rc;
	blobmsg_buf_init(&b);
	blobmsg_add_string(&b, "state", state_name(state));
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int tofd_record_start(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct blob_attr *tb[__REC_MAX];
	struct msg_rec m;
	struct stat st;
	const char *dir, *arr;
	int arrays;

	blobmsg_parse(rec_policy, __REC_MAX, tb, blob_data(msg), blob_len(msg));
	dir = tb[REC_DIR] ? blobmsg_get_string(tb[REC_DIR]) : NULL;
	arr = tb[REC_ARRAYS] ? blobmsg_get_string(tb[REC_ARRAYS]) : "depth+amp";
	if (!strcmp(arr, "depth"))
		arrays = ARR_DEPTH;
	else if (!strcmp(arr, "depth+amp"))
		arrays = ARR_DEPTH | ARR_AMP;
	else if (!strcmp(arr, "all"))
		arrays = ARR_DEPTH | ARR_AMP | ARR_AMB;
	else
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[REC_HZ]) {
		int v = (int)blobmsg_get_u32(tb[REC_HZ]);
		if (v < HZ_MIN || v > HZ_MAX)
			return UBUS_STATUS_INVALID_ARGUMENT;
		hz = v;
	}
	if (!dir || stat(dir, &st) || !S_ISDIR(st.st_mode))
		return UBUS_STATUS_NOT_FOUND;
	if (rec.active)
		return UBUS_STATUS_NO_DATA;            /* 409 */
	if (state == ST_IDLE) {
		/* recording needs the stream: start it, stop it again when the
		 * recording ends (a capture session owns the stream) */
		int rc = stream_start();
		if (rc)
			return rc;
		stream_by_record = 1;
	}
	memset(&m, 0, sizeof(m));
	m.type = 'R';
	m.arrays = (uint16_t)arrays;
	snprintf(m.path, sizeof(m.path), "%s/tof.rgtof", dir);
	if (send_all(chan, &m, sizeof(m)) != 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	memset(&rec, 0, sizeof(rec));
	rec.active = 1;
	rec.arrays = arrays;
	snprintf(rec.path, sizeof(rec.path), "%s", m.path);
	/* the child confirms by its next frame (rec_open) or a 'D' if the open
	 * failed; the reply is the request echo, like sensord's record.start */
	blobmsg_buf_init(&b);
	blobmsg_add_string(&b, "file", "tof.rgtof");
	blobmsg_add_string(&b, "format", "rgtof1");
	blobmsg_add_u32(&b, "zw", ZW);
	blobmsg_add_u32(&b, "zh", ZH);
	blobmsg_add_u32(&b, "hz", hz);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int tofd_record_stop(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	if (chan >= 0 && rec.active)
		send_all(chan, "r", 1);
	/* let the child's 'D' land: bounded wait so the reply carries the totals */
	uint64_t deadline = now_ms() + 1500;
	while (rec.active && chan >= 0 && now_ms() < deadline) {
		struct pollfd pf = { .fd = chan, .events = POLLIN };
		if (poll(&pf, 1, 100) > 0)
			child_read(&fd_watch, 0);
	}
	rec.active = 0;
	if (stream_by_record) {
		stream_by_record = 0;
		stream_stop();
	}
	blobmsg_buf_init(&b);
	blobmsg_add_string(&b, "file", rec.path);
	blobmsg_add_u32(&b, "frames", rec.frames);
	blobmsg_add_u64(&b, "bytes", rec.bytes);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int tofd_record_status(struct ubus_context *c, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	blobmsg_buf_init(&b);
	blobmsg_add_u8(&b, "active", rec.active);
	blobmsg_add_u32(&b, "frames", rec.frames);
	blobmsg_add_u64(&b, "bytes", rec.bytes);
	blobmsg_add_u32(&b, "arrays", rec.arrays);
	if (rec.frames || rec.active)
		blobmsg_add_string(&b, "file", rec.path);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static const struct ubus_method tofd_methods[] = {
	UBUS_METHOD_NOARG("tof.status", tofd_status),
	UBUS_METHOD("tof.start", tofd_start, start_policy),
	UBUS_METHOD_NOARG("tof.stop", tofd_stop),
	UBUS_METHOD("tof.flip.set", tofd_flip_set, flip_policy),
	UBUS_METHOD("tof.record.start", tofd_record_start, rec_policy),
	UBUS_METHOD_NOARG("tof.record.stop", tofd_record_stop),
	UBUS_METHOD_NOARG("tof.record.status", tofd_record_status),
};

static struct ubus_object_type tofd_type =
	UBUS_OBJECT_TYPE("regoggles.tof", tofd_methods);

static struct ubus_object tofd_obj = {
	.name = "regoggles.tof",
	.type = &tofd_type,
	.methods = tofd_methods,
	.n_methods = ARRAY_SIZE(tofd_methods),
};

/* ── main ────────────────────────────────────────────────────────── */

static void conn_lost(struct ubus_context *c)
{
	fprintf(stderr, "tofd: ubus connection LOST, exiting\n");
	uloop_end();
}

static void fatalsig(int sig)
{
	fprintf(stderr, "tofd: fatal signal %d\n", sig);
	signal(sig, SIG_DFL);
	raise(sig);
}

/* TERM unwinds like a clean exit: the child is asked to stop (its exit is
 * the only clean release of the video node); after 2 s we leave anyway —
 * the child then sees EOF and exits on its own. */
static void stopsig(int sig)
{
	static int once;

	if (once++)
		_exit(1);
	alarm(2);
	if (chan >= 0)
		send_all(chan, "S", 1);
	uloop_end();
}

int main(void)
{
	regoggles_version_publish("regoggles-tofd");
	int tries = 0;

	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	signal(SIGTERM, stopsig);
	signal(SIGINT, stopsig);
	signal(SIGALRM, stopsig);
	signal(SIGSEGV, fatalsig);
	signal(SIGABRT, fatalsig);
	/* uloop would reap the streamer child first and its exit status
	 * (the "streamer exit N" diagnostic) would be lost */
	uloop_handle_sigchld = false;
	uloop_init();
	sample_timer.cb = sample_tick;
	watch_timer.cb = watch_tick;
	mkdir(RUN_DIR, 0755);
	unlink(FRAME_FILE);

	do {
		ctx = ubus_connect(getenv("REGOGGLES_UBUS_SOCK"));
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "tofd: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ctx->connection_lost = conn_lost;
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &tofd_obj)) {
		fprintf(stderr, "tofd: ubus_add_object failed\n");
		return 1;
	}
	fprintf(stderr, "tofd: %s (%s)\n", node_present() ? "ToF node present" : "no ToF node",
		NODE);
	uloop_run();
	if (chan >= 0 && child > 0) {
		/* clean shutdown: wait for the streamer to release the node */
		send_all(chan, "S", 1);
		uint64_t deadline = now_ms() + 2000;
		while (child > 0 && now_ms() < deadline) {
			struct pollfd pf = { .fd = chan, .events = POLLIN };
			if (poll(&pf, 1, 100) > 0)
				child_read(&fd_watch, 0);
		}
	}
	fprintf(stderr, "tofd: exit\n");
	ubus_free(ctx);
	uloop_done();
	return 0;
}
