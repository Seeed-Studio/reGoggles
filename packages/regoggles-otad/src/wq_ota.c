/* wq_ota — WQ companion firmware OTA (RG protocol, OTA service 0x06 over
 * /dev/wq_ota). Ported from the bench tool rg_ota_cdev.c; frame and
 * session semantics are unchanged:
 *   REQ  [52 47 | CHK | FLAGS | SEQ | RSV | LEN_le | SVC | CMD | PLEN_le | payload | CRC16]
 *   RSP  payload = [req_seq:2][body 40 B]
 *   QUERY -> BEGIN -> fragment batches (16 pages, one fragment on the wire
 *   at a time, the last one asks for the durable ack) -> COMMIT. COMMIT
 *   only stages the image: the WQ switches to it on its next reset, which
 *   the caller asks for (wq_ota_reset); the WQ is the board's power
 *   authority, so the V881 goes down with it.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>

#include "wq_ota.h"

#define WQ_OTA_DEV "/dev/wq_ota"
#define SVC_OTA 0x06
#define OP_CAPS 0
#define OP_BEGIN 1
#define OP_FRAGMENT 2
#define OP_QUERY 3
#define OP_COMMIT 4
#define OP_ABORT 5
#define IMG_MAGIC 0xABCD6543u
#define IMG_MAX_BYTES (16u << 20)
#define RX_BUF_SIZE 65536
#define RSP_BODY 40

struct ota_rsp {
	int32_t result;
	uint32_t transfer_id, durable_offset, next_batch_id, last_batch_id;
	uint32_t last_batch_crc32, space_size, image_crc32;
	uint32_t max_fragment_len, max_pages_per_batch;
	uint32_t state, ack_class, secure_ota, expected_fragment_index;
};

static int fd = -1;
static uint8_t rx[RX_BUF_SIZE];
static unsigned rx_len;
static uint8_t oseq;

/* ── crc ─────────────────────────────────────────────────────── */
static uint16_t crc16_ccitt_false(const uint8_t *p, int n)
{
	uint16_t crc = 0xFFFF;
	while (n--) {
		crc ^= (uint16_t)(*p++ << 8);
		for (int i = 0; i < 8; i++)
			crc = (uint16_t)((crc & 0x8000) ? ((crc << 1) ^ 0x1021) : (crc << 1));
	}
	return crc;
}

static uint32_t crc32_tab[256];
static uint32_t crc32(const uint8_t *p, size_t n)
{
	uint32_t c = 0xFFFFFFFFu;
	if (!crc32_tab[1])
		for (int k = 0; k < 256; k++) {
			uint32_t v = (uint32_t)k;
			for (int b = 0; b < 8; b++)
				v = (v & 1) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1);
			crc32_tab[k] = v;
		}
	while (n--)
		c = crc32_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ── link ───────────────────────────────────────────────────── */
/* /dev/wq_ota forwards one frame per write(), verified whole. */
static int lk_tx(const uint8_t *p, int n)
{
	int off = 0;
	while (off < n) {
		ssize_t w = write(fd, p + off, n - off);
		if (w > 0) {
			off += (int)w;
			continue;
		}
		if (w < 0 && errno != EAGAIN && errno != EINTR)
			return -1;
		usleep(2000);
	}
	return 0;
}

static unsigned rx_resyncs;

static void lk_pump(void)
{
	while (rx_len >= RX_BUF_SIZE - 1) {
		/* full of bytes no frame starts in: keep the tail, drop the rest */
		memmove(rx, rx + rx_len - 16, 16);
		rx_len = 16;
		rx_resyncs++;
	}
	while (rx_len < RX_BUF_SIZE - 1) {
		ssize_t n = read(fd, rx + rx_len, RX_BUF_SIZE - rx_len);
		if (n <= 0)
			return;
		rx_len += (unsigned)n;
	}
}

static int frame_build(uint8_t *out, uint8_t seq, uint8_t cmd,
		       const uint8_t *payload, uint16_t plen)
{
	uint8_t *p = out;
	uint16_t len = (uint16_t)(4 + plen);
	*p++ = 0x52; *p++ = 0x47;
	*p++ = 0;                          /* CHK, filled below */
	*p++ = 0x30;                       /* fixed REQ, needs an ack */
	*p++ = seq;
	*p++ = 0x00;
	*p++ = (uint8_t)(len & 0xFF);
	*p++ = (uint8_t)(len >> 8);
	p[-6] = (uint8_t)(0x30 + seq + 0 + (len & 0xFF) + (len >> 8));
	*p++ = SVC_OTA;
	*p++ = cmd;
	*p++ = (uint8_t)(plen & 0xFF);
	*p++ = (uint8_t)(plen >> 8);
	memcpy(p, payload, plen);
	p += plen;
	uint16_t c = crc16_ccitt_false(out + 8, len);
	*p++ = (uint8_t)(c & 0xFF); *p++ = (uint8_t)(c >> 8);
	return (int)(p - out);
}

/* 0 = no frame, 1 = RSP frame, -1 = other (ACK) frame */
static int frame_next(uint8_t *seq_out, uint8_t *cmd_out,
		      uint8_t *body_out, int body_cap, int *body_len)
{
	unsigned i = 0;
	while (i + 12 <= rx_len) {
		if (rx[i] != 0x52 || rx[i + 1] != 0x47) { i++; continue; }
		if (rx[i + 2] != (uint8_t)(rx[i + 3] + rx[i + 4] + rx[i + 5]
					  + rx[i + 6] + rx[i + 7])) { i++; continue; }
		uint16_t len = (uint16_t)(rx[i + 6] | (rx[i + 7] << 8));
		unsigned end = i + 8 + len + 2;
		if (end > rx_len) {
			memmove(rx, rx + i, rx_len - i);
			rx_len -= i;
			return 0;
		}
		const uint8_t *body = rx + i + 8;
		uint8_t type = (uint8_t)(rx[i + 3] >> 5);
		uint16_t wcrc = (uint16_t)(rx[i + 8 + len] | (rx[i + 9 + len] << 8));
		int ok = (crc16_ccitt_false(body, len) == wcrc);
		uint8_t seq = rx[i + 4];
		memmove(rx, rx + end, rx_len - end);
		rx_len -= end;
		if (!ok) {
						                   /* bad frame: drop, look for the next */
			continue;
		}
		if (len < 4)
			return -1;           /* ACK carries no message header */
		*seq_out = seq;
		*cmd_out = body[1];
		int bl = body[2] | (body[3] << 8);
		if (bl > body_cap)
			bl = body_cap;
		memcpy(body_out, body + 4, bl);
		*body_len = bl;
		return (type == 2) ? 1 : -1;   /* only RSP correlates to a request */
	}
	return 0;
}

/* ── OTA semantics ──────────────────────────────────────────── */
static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int rsp_decode(struct ota_rsp *o, const uint8_t *rsp_payload, int len)
{
	const uint8_t *b;
	if (len < 2 + RSP_BODY)
		return -1;
	b = rsp_payload + 2;               /* past the req_seq echo */
	o->result = (int32_t)le32(b);          b += 4;
	o->transfer_id = le32(b);              b += 4;
	o->durable_offset = le32(b);           b += 4;
	o->next_batch_id = le32(b);            b += 4;
	o->last_batch_id = le32(b);            b += 4;
	o->last_batch_crc32 = le32(b);         b += 4;
	o->space_size = le32(b);               b += 4;
	o->image_crc32 = le32(b);              b += 4;
	o->max_fragment_len = b[0] | (b[1] << 8); b += 2;
	o->max_pages_per_batch = b[0];         b += 1;
	o->state = b[0];                       b += 1;
	o->ack_class = b[0];                   b += 1;
	o->secure_ota = b[0];                  b += 1;
	o->expected_fragment_index = b[0] | (b[1] << 8);
	return 0;
}

static int send_req(uint8_t *seq_out, uint8_t cmd, const uint8_t *payload, uint16_t plen)
{
	uint8_t frame[512];
	int n = frame_build(frame, *seq_out, cmd, payload, plen);
	return lk_tx(frame, n);
}

static int wait_rsp(uint8_t req_seq, uint8_t expect_cmd, uint8_t *out_payload,
		    int out_cap, int *out_len, int timeout_ms)
{
	long long deadline = now_ms() + timeout_ms;
	while (now_ms() < deadline) {
		uint8_t seq, cmd;
		int bl = 0;
		lk_pump();
		for (;;) {
			int r = frame_next(&seq, &cmd, out_payload, out_cap, &bl);
			if (r == 0)
				break;
			if (r == 1 && cmd == expect_cmd && bl >= 2 &&
			    out_payload[0] == req_seq && out_payload[1] == 0x00) {
				*out_len = bl;
				return 0;
			}
			bl = 0;
		}
		usleep(1000);
	}
	return -1;
}

/* Sends one frame and waits for its FRAGMENT reply; 0 = decoded into *o,
 * -1 = no reply, -2 = link write failed, -3 = undecodable reply. */
static int frag_xfer(const uint8_t *frame, int frame_len, uint8_t seq,
		     int timeout_ms, struct ota_rsp *o)
{
	uint8_t rseq, rcmd, buf[64];
	int bl = 0;
	if (lk_tx(frame, frame_len) != 0)
		return -2;
	long long deadline = now_ms() + timeout_ms;
	while (now_ms() < deadline) {
		lk_pump();
		for (;;) {
			int r = frame_next(&rseq, &rcmd, buf, sizeof(buf), &bl);
			if (r == 0)
				break;
			if (r == 1 && rcmd == OP_FRAGMENT && bl >= 2 &&
			    buf[0] == seq && buf[1] == 0x00)
				return rsp_decode(o, buf, bl) == 0 ? 0 : -3;
			bl = 0;
		}
		usleep(1000);
	}
	return -1;
}

static int ota_query(struct wq_ota_info *q)
{
	uint8_t buf[64];
	int bl = 0;
	uint8_t seq = oseq++;
	struct ota_rsp o;
	if (send_req(&seq, OP_QUERY, buf, 0) != 0)
		return -1;
	if (wait_rsp(seq, OP_QUERY, buf, sizeof(buf), &bl, 2500) != 0)
		return -1;
	if (rsp_decode(&o, buf, bl) != 0)
		return -1;
	memset(q, 0, sizeof(*q));
	q->result = o.result;
	q->transfer_id = o.transfer_id;
	q->durable_offset = o.durable_offset;
	q->space_size = o.space_size;
	q->image_crc32 = o.image_crc32;
	q->max_fragment_len = o.max_fragment_len;
	q->max_pages_per_batch = o.max_pages_per_batch;
	q->state = o.state;
	q->ack_class = o.ack_class;
	q->secure_ota = o.secure_ota;
	q->expected_fragment_index = o.expected_fragment_index;
	return 0;
}

static int ota_abort_tid(uint32_t tid)
{
	uint8_t p[4], buf[64];
	int bl = 0;
	uint8_t seq;
	struct ota_rsp o;
	p[0] = (uint8_t)tid; p[1] = (uint8_t)(tid >> 8);
	p[2] = (uint8_t)(tid >> 16); p[3] = (uint8_t)(tid >> 24);
	seq = oseq++;
	if (send_req(&seq, OP_ABORT, p, 4) != 0)
		return -1;
	if (wait_rsp(seq, OP_ABORT, buf, sizeof(buf), &bl, 5000) != 0)
		return -1;
	return rsp_decode(&o, buf, bl);
}

static int ota_begin(uint32_t transfer_id, const uint8_t *img, size_t img_len,
		     uint32_t *durable_offset)
{
	uint8_t p[12], buf[64];
	int bl = 0;
	uint32_t c = crc32(img, img_len);
	struct ota_rsp o;
	uint8_t seq;
	for (int i = 0; i < 4; i++)
		p[i] = (uint8_t)(transfer_id >> (8 * i));
	for (int i = 0; i < 4; i++)
		p[4 + i] = (uint8_t)(img_len >> (8 * i));
	for (int i = 0; i < 4; i++)
		p[8 + i] = (uint8_t)(c >> (8 * i));
	seq = oseq++;
	if (send_req(&seq, OP_BEGIN, p, 12) != 0)
		return -1;
	if (wait_rsp(seq, OP_BEGIN, buf, sizeof(buf), &bl, 8000) != 0)
		return -1;
	if (rsp_decode(&o, buf, bl) != 0)
		return -1;
	if (o.result != 0 || o.ack_class != 2)
		return -2;                   /* rejected by the WQ */
	*durable_offset = o.durable_offset;
	return 0;
}

/* ── public ─────────────────────────────────────────────────── */
#define WQ_DRV_DIR "/sys/bus/serial/drivers/wq7036"

int wq_ota_present(void)
{
	return access(WQ_OTA_DEV, R_OK | W_OK) == 0;
}

/* The companion firmware number (YYYYMMDDNN) from the driver's fw_version sysfs (cached by the
 * driver at link-up; "" when the WQ never answered or the link is down).
 * otad reports it as the "current version" next to an install. */
void wq_ota_fw_version(char *out, size_t len)
{
	char path[320] = "";
	DIR *d = opendir(WQ_DRV_DIR);
	struct dirent *ent;

	out[0] = 0;
	if (!d)
		return;
	while ((ent = readdir(d))) {
		char p[320];

		if (ent->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s/fw_version", WQ_DRV_DIR,
			 ent->d_name);
		if (access(p, R_OK) == 0) {
			snprintf(path, sizeof(path), "%s", p);
			break;
		}
	}
	closedir(d);
	if (!path[0])
		return;
	{
		FILE *f = fopen(path, "r");

		if (!f)
			return;
		if (fgets(out, len, f)) {
			out[strcspn(out, "\r\n")] = 0;
			if (!strcmp(out, "unknown"))
				out[0] = 0;
		}
		fclose(f);
	}
}

/* Asks the WQ to reset through the driver's wq_reset sysfs file (SYS
 * RESET, answered before the WQ goes down). 0 = answered, -1 = no such
 * file or no answer. */
int wq_ota_reset(void)
{
	char path[320] = "";
	DIR *d = opendir(WQ_DRV_DIR);
	struct dirent *ent;
	int rc = -1;

	if (!d)
		return -1;
	while ((ent = readdir(d))) {
		char p[320];

		if (ent->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s/wq_reset", WQ_DRV_DIR, ent->d_name);
		if (access(p, W_OK) == 0) {
			snprintf(path, sizeof(path), "%s", p);
			break;
		}
	}
	closedir(d);
	if (path[0]) {
		int rfd = open(path, O_WRONLY);

		if (rfd >= 0) {
			if (write(rfd, "1", 1) == 1)
				rc = 0;
			close(rfd);
		}
	}
	return rc;
}

int wq_ota_query(struct wq_ota_info *q)
{
	int rc;
	fd = open(WQ_OTA_DEV, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0)
		return -1;
	rx_len = 0;
	oseq = 0x10;
	rc = ota_query(q);
	close(fd);
	fd = -1;
	return rc;
}

static void put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++)
		p[i] = (uint8_t)(v >> (8 * i));
}

/* 0 = committed, 1 = nothing to do (already committed), -1 = failed
 * (err holds the reason). progress(pct 0..100, stage) runs on the
 * caller's thread between batches. */
int wq_ota_install(const char *path, wq_ota_progress progress, void *cb_arg,
		   const volatile int *cancel, char *err, size_t errlen)
{
	struct stat st;
	uint8_t *img = NULL;
	size_t img_len = 0;
	struct wq_ota_info q;
	uint32_t transfer_id, durable_offset = 0, img_crc;
	long long started;
	struct ota_rsp dummy;
	int rc = -1;

	err[0] = '\0';
	if (stat(path, &st) != 0 || st.st_size < 4 || (size_t)st.st_size > IMG_MAX_BYTES) {
		snprintf(err, errlen, "image missing or oversized (max %d MB)", IMG_MAX_BYTES >> 20);
		return -1;
	}
	img = malloc(st.st_size);
	if (!img) {
		snprintf(err, errlen, "out of memory");
		return -1;
	}
	int f = open(path, O_RDONLY);
	if (f >= 0) {
		while (img_len < (size_t)st.st_size) {
			ssize_t n = read(f, img + img_len, st.st_size - img_len);
			if (n <= 0)
				break;
			img_len += (size_t)n;
		}
		close(f);
	}
	if (img_len < 4 || le32(img) != IMG_MAGIC) {
		snprintf(err, errlen, "not a WQ fota image (magic)");
		free(img);
		return -1;
	}
	fd = open(WQ_OTA_DEV, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		snprintf(err, errlen, "cannot open %s", WQ_OTA_DEV);
		free(img);
		return -1;
	}
	rx_len = 0;
	oseq = 0x10;
	img_crc = crc32(img, img_len);
	transfer_id = img_crc ^ 0x52A7C1E9u;
	if (!transfer_id)
		transfer_id = 1;
	if (progress)
		progress(cb_arg, 0, "query");
	if (ota_query(&q) != 0) {
		snprintf(err, errlen, "WQ did not answer (link dead)");
		goto out;
	}
	if (q.result != 0) {
		snprintf(err, errlen, "WQ OTA query result %d", q.result);
		goto out;
	}
	/* re-running the committed image is the common bench case */
	if (q.state == 2 && q.transfer_id == transfer_id && q.image_crc32 == img_crc) {
		if (progress)
			progress(cb_arg, 100, "already-committed");
		free(img);
		close(fd);
		fd = -1;
		return 1;
	}
	if (q.state == 1 && q.transfer_id == transfer_id && q.image_crc32 == img_crc) {
		durable_offset = q.durable_offset;    /* own interrupted session */
		if (progress)
			progress(cb_arg, (int)(durable_offset * 100 / img_len), "resume");
	} else {
		if (q.transfer_id != 0) {
			ota_abort_tid(q.transfer_id); /* foreign session; a
			       committed one cannot be aborted, BEGIN anyway */
			ota_query(&q);
		}
		if (progress)
			progress(cb_arg, 0, "begin");
		if (ota_begin(transfer_id, img, img_len, &durable_offset) != 0) {
			snprintf(err, errlen, "WQ rejected OTA begin (state %d)", q.state);
			goto out;
		}
	}

	{
		size_t batch_bytes = (size_t)q.max_pages_per_batch * 256;
		size_t frag_limit = q.max_fragment_len ? q.max_fragment_len : 448;
		if (!batch_bytes)
			batch_bytes = 4096;
		if (frag_limit > 448)
			frag_limit = 448;
		uint8_t *blob = malloc(8 + 4 + 24 + frag_limit + 2);
		if (!blob) {
			snprintf(err, errlen, "out of memory");
			goto out;
		}
		started = now_ms();
		while (durable_offset < img_len) {
			size_t batch_len = img_len - durable_offset < batch_bytes ?
					   img_len - durable_offset : batch_bytes;
			const uint8_t *batch = img + durable_offset;
			uint32_t batch_crc = crc32(batch, batch_len);
			uint32_t batch_id = (uint32_t)(durable_offset / batch_bytes + 1);
			unsigned nfrag = (unsigned)((batch_len + frag_limit - 1) / frag_limit);
			if (cancel && *cancel) {
				ota_abort_tid(transfer_id);
				snprintf(err, errlen, "cancelled");
				free(blob);
				goto out;
			}
			/* One fragment on the wire at a time. A whole batch burst
			 * makes the WQ mislabel its replies (answers echo a
			 * neighbouring seq and the batch never turns durable);
			 * a round trip is ~25 ms, so stop-and-wait is the
			 * cheaper side to hold. */
			unsigned fi = 0;
			int batch_ok = 0, xrc = 0;
			struct ota_rsp fr;
			memset(&fr, 0, sizeof(fr));
			for (int attempt = 0; attempt < 8 && !batch_ok; attempt++) {
				for (; fi < nfrag && fi < 12; fi++) {
					size_t foff = fi * frag_limit;
					size_t flen = batch_len - foff < frag_limit ? batch_len - foff : frag_limit;
					uint8_t hdr[24];
					memset(hdr, 0, sizeof(hdr));
					put32(hdr, transfer_id);
					put32(hdr + 4, batch_id);
					put32(hdr + 8, (uint32_t)durable_offset);
					hdr[12] = (uint8_t)batch_len; hdr[13] = (uint8_t)(batch_len >> 8);
					hdr[14] = (uint8_t)foff; hdr[15] = (uint8_t)(foff >> 8);
					hdr[16] = (uint8_t)flen; hdr[17] = (uint8_t)(flen >> 8);
					hdr[18] = (uint8_t)nfrag;
					hdr[19] = (uint8_t)fi;
					put32(hdr + 20, batch_crc);
					uint8_t seq = oseq++;
					uint8_t tail = (fi == nfrag - 1);
					uint16_t len = (uint16_t)(4 + 24 + flen);
					blob[0] = 0x52; blob[1] = 0x47;
					blob[3] = 0x30; blob[4] = seq; blob[5] = 0;
					blob[6] = (uint8_t)(len & 0xFF); blob[7] = (uint8_t)(len >> 8);
					blob[2] = (uint8_t)(0x30 + seq + (len & 0xFF) + (len >> 8));
					blob[8] = SVC_OTA; blob[9] = OP_FRAGMENT;
					blob[10] = (uint8_t)((24 + flen) & 0xFF); blob[11] = (uint8_t)((24 + flen) >> 8);
					memcpy(blob + 12, hdr, 24);
					memcpy(blob + 36, batch + foff, flen);
					uint16_t c = crc16_ccitt_false(blob + 8, len);
					blob[8 + len] = (uint8_t)(c & 0xFF);
					blob[9 + len] = (uint8_t)(c >> 8);
					/* the tail fragment pays for the flash write of the batch */
					xrc = frag_xfer(blob, 8 + len + 2, seq, tail ? 15000 : 3000, &fr);
					if (xrc != 0 || fr.result != 0 || fr.ack_class != (tail ? 2 : 1))
						break;
					if (tail)
						durable_offset = fr.durable_offset;
				}
				if (fi >= nfrag || fi >= 12) {
					batch_ok = 1;
					break;
				}
				if (cancel && *cancel)
					break;
			}
			if (!batch_ok) {
				/* Replies can go missing while the WQ still takes the
				 * batch (8 of 10 acks seen, durable offset = batch
				 * end): its offset is the truth. */
				struct wq_ota_info s;

				if (ota_query(&s) == 0 && s.result == 0 && s.state == 1 &&
				    s.transfer_id == transfer_id &&
				    s.durable_offset >= durable_offset + batch_len) {
					durable_offset = s.durable_offset;
					batch_ok = 1;
				}
			}
			if (cancel && *cancel) {
				ota_abort_tid(transfer_id);
				snprintf(err, errlen, "cancelled");
				free(blob);
				goto out;
			}
			if (!batch_ok) {
				snprintf(err, errlen, "fragment %u/%u not acked (batch %d, rc %d result %d ack %u; %u B unparsed, %u resyncs)",
					 fi + 1, nfrag, batch_id, xrc, fr.result, fr.ack_class, rx_len, rx_resyncs);
				free(blob);
				goto out;
			}
			if (progress)
				progress(cb_arg, (int)(durable_offset * 100 / img_len), "upload");
		}
		free(blob);
		(void)dummy;
		(void)started;
	}

	if (cancel && *cancel) {
		ota_abort_tid(transfer_id);
		snprintf(err, errlen, "cancelled");
		goto out;
	}
	if (progress)
		progress(cb_arg, 100, "commit");
	{
		uint8_t p[4], buf[64];
		int bl = 0;
		uint8_t seq;
		struct ota_rsp c;
		put32(p, transfer_id);
		seq = oseq++;
		if (send_req(&seq, OP_COMMIT, p, 4) != 0 ||
		    wait_rsp(seq, OP_COMMIT, buf, sizeof(buf), &bl, 12000) != 0) {
			snprintf(err, errlen, "commit: no answer from the WQ");
			goto out;
		}
		if (rsp_decode(&c, buf, bl) != 0 || c.result != 0 || c.ack_class != 2) {
			snprintf(err, errlen, "commit rejected (result %d)", c.result);
			goto out;
		}
	}
	rc = 0;                                /* staged: the caller asks for the reset */
out:
	free(img);
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
	return rc;
}
