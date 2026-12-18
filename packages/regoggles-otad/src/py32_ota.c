/*
 * py32_ota.c — upgrade of the PY32 camera-2 bridge through the kernel
 * driver's sysfs (contract: py32_ota.h, mcu/py32-i2c-proxy/src/py32_proto.h).
 *
 * Sequence: stay in the bootloader → begin (erase the inactive slot) →
 * one page at a time (data burst, flash) → finalize (the MCU verifies the
 * whole image) → activate → the new application confirms itself after
 * PY32_CONFIRM_S seconds; otad reports success only when that happened, so
 * an image that dies after starting reads as "rolled back", never as done.
 * Nothing here can brick the module: the active slot is never touched until
 * the new image verified, and the bootloader rolls back on its own.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "py32_ota.h"

#define POLL_MS		20

static const char *const ota_err[] = {
	"none", "state", "size", "flash", "incomplete", "header", "wrong slot", "crc"
};

const char *py32_ota_err_str(unsigned err)
{
	return err < sizeof(ota_err) / sizeof(ota_err[0]) ? ota_err[err] : "?";
}

static uint32_t le32(const void *p)
{
	const unsigned char *b = p;
	return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint32_t crc32_buf(const unsigned char *p, size_t n)
{
	uint32_t c = 0xFFFFFFFFu;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
	}
	return ~c;
}

/* ---- driver sysfs ---------------------------------------------------- */

static int read_attr(const char *attr, char *buf, size_t len)
{
	char path[128];
	int fd, n;

	snprintf(path, sizeof path, "%s/%s", PY32_SYS_DIR, attr);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	buf[n] = '\0';
	return 0;
}

static int write_attr(const char *attr, const void *buf, size_t len)
{
	char path[128];
	int fd;
	ssize_t n;

	snprintf(path, sizeof path, "%s/%s", PY32_SYS_DIR, attr);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = write(fd, buf, len);
	close(fd);
	if (n < 0)
		return -errno;
	return (size_t)n == len ? 0 : -EIO;
}

/* "key=value key=value": the value as an integer in the given base */
static int kv_int(const char *line, const char *key, int base, unsigned *out)
{
	size_t kl = strlen(key);
	const char *p = line;

	while ((p = strstr(p, key)) != NULL) {
		if ((p == line || p[-1] == ' ') && p[kl] == '=') {
			char *end;
			*out = (unsigned)strtoul(p + kl + 1, &end, base);
			if (end != p + kl + 1)
				return 0;
			return -1;
		}
		p += kl;
	}
	return -1;
}

static int kv_char(const char *line, const char *key, char *out)
{
	size_t kl = strlen(key);
	const char *p = line;

	while ((p = strstr(p, key)) != NULL) {
		if ((p == line || p[-1] == ' ') && p[kl] == '=' && p[kl + 1] && p[kl + 1] != ' ') {
			*out = p[kl + 1];
			return 0;
		}
		p += kl;
	}
	return -1;
}

/* the chip's unique ID: the driver's chip_id attribute, firmware 0x53 on;
 * 0 with the hex digits in out, -errno without it */
int py32_chip_id(char *out, size_t len)
{
	return read_attr("chip_id", out, len);
}

int py32_fw_state(struct py32_fw *st)
{
	char line[512];
	int rc = read_attr("fw_state", line, sizeof line);
	if (rc)
		return rc;
	memset(st, 0, sizeof *st);
	unsigned v;
	if (kv_int(line, "version", 0, &st->version) < 0 ||
	    kv_int(line, "build", 16, &st->build) < 0 ||
	    kv_int(line, "a_valid", 10, &v) < 0)
		return -EIO;
	st->a_valid = v != 0;
	if (kv_int(line, "b_valid", 10, &v) < 0)
		return -EIO;
	st->b_valid = v != 0;
	if (kv_int(line, "boot", 10, &v) < 0)
		return -EIO;
	st->boot = v != 0;
	if (kv_int(line, "trial", 10, &v) < 0)
		return -EIO;
	st->trial = v != 0;
	kv_int(line, "strikes", 10, &st->strikes);
	kv_int(line, "cause", 0, &st->cause);
	if (kv_char(line, "active", &st->active) < 0)
		st->active = 'A';
	return 0;
}

int py32_ota_status(struct py32_ota_st *st)
{
	char line[256];
	int rc = read_attr("ota_status", line, sizeof line);
	if (rc)
		return rc;
	memset(st, 0, sizeof *st);
	if (kv_int(line, "state", 10, &st->state) < 0 ||
	    kv_int(line, "error", 10, &st->error) < 0 ||
	    kv_int(line, "offset", 10, &st->offset) < 0)
		return -EIO;
	kv_int(line, "buflen", 10, &st->buflen);
	kv_int(line, "tflash", 10, &st->tflash);
	kv_int(line, "terase", 10, &st->terase);
	return 0;
}

/* the bridge may be resetting or rolling back for a few seconds: give it
 * this long to answer before a caller concludes it is gone */
int py32_fw_state_retry(struct py32_fw *st, int timeout_ms)
{
	int waited = 0, rc;
	for (;;) {
		rc = py32_fw_state(st);
		if (rc == 0)
			return 0;
		if (waited >= timeout_ms)
			return rc;
		usleep(POLL_MS * 1000);
		waited += POLL_MS;
	}
}

int py32_ctl(const char *cmd)
{
	return write_attr("ctl", cmd, strlen(cmd));
}

/* poll fw_state until the application answers (version 0: any) */
int py32_wait_app(unsigned version, int timeout_ms, struct py32_fw *st)
{
	int waited = 0;
	for (;;) {
		if (py32_fw_state(st) == 0 && !st->boot &&
		    (version == 0 || st->version == version))
			return 0;
		if (waited >= timeout_ms)
			return -ETIMEDOUT;
		usleep(POLL_MS * 1000);
		waited += POLL_MS;
	}
}

/* Called at startup and by the rollback: nothing of ours owns the upgrade
 * block then, so a non-idle state is an abandoned session (the host went
 * down mid-install) and the module is sent back to its application. */
int py32_abort_idle(void)
{
	struct py32_fw st;

	if (py32_fw_state(&st) != 0 || !st.boot)
		return -EALREADY;          /* nothing to do */
	return py32_ctl("abort");
}

/* the packed dual image names the version and build it carries */
int py32_image_ids(const char *path, unsigned *version, unsigned *build)
{
	unsigned char h[PY32_CT_HDR_SIZE];
	FILE *f = fopen(path, "r");
	int ok = -1;

	if (!f)
		return -1;
	if (fread(h, 1, sizeof h, f) == sizeof h &&
	    (h[0] | (h[1] << 8) | (h[2] << 16) | ((unsigned)h[3] << 24)) == PY32_CT_MAGIC) {
		*version = h[4];
		*build = h[8] | (h[9] << 8) | (h[10] << 16) | ((unsigned)h[11] << 24);
		ok = 0;
	}
	fclose(f);
	return ok;
}

/* ---- the upgrade ----------------------------------------------------- */

static int wait_boot(int timeout_ms)
{
	struct py32_fw st;
	int waited = 0;
	for (;;) {
		if (py32_fw_state(&st) == 0 && st.boot)
			return 0;
		if (waited >= timeout_ms)
			return -ETIMEDOUT;
		usleep(POLL_MS * 1000);
		waited += POLL_MS;
	}
}

/* 0 = reached the wanted state, 1 = the bootloader reported an error */
static int wait_ota(unsigned want, int timeout_ms, int interval_ms,
		    struct py32_ota_st *st)
{
	int waited = 0;
	for (;;) {
		if (py32_ota_status(st) == 0) {
			if (st->state == want)
				return 0;
			if (st->state == 5)
				return 1;
		}
		if (waited >= timeout_ms)
			return -ETIMEDOUT;
		usleep(interval_ms * 1000);
		waited += interval_ms;
	}
}

int py32_upgrade(const char *path, volatile int *cancel, py32_progress_cb cb,
		 void *arg, char *errmsg, size_t len)
{
	struct stat sb;
	struct py32_fw fw;
	struct py32_ota_st ot;
	unsigned char *buf = NULL, *img;
	char cmd[64];
	const char *why = NULL;
	ssize_t got;
	size_t size, pages, i, n;
	unsigned version, build, link, length, crc, slot_base;
	int fd = -1, rc = -EIO, r;
	char slot, target;

	*errmsg = '\0';
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		snprintf(errmsg, len, "cannot open %s", path);
		return -errno;
	}
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    sb.st_size < (off_t)(PY32_HDR_SIZE + 64) || sb.st_size > (off_t)PY32_IMG_MAX_BYTES) {
		snprintf(errmsg, len, "not a PY32 image (size %ld)", (long)sb.st_size);
		rc = -EINVAL;
		goto out;
	}
	buf = malloc((size_t)sb.st_size);
	if (!buf) {
		rc = -ENOMEM;
		goto out;
	}
	got = read(fd, buf, (size_t)sb.st_size);
	if (got != sb.st_size) {
		snprintf(errmsg, len, "short read on %s", path);
		rc = -EIO;
		goto out;
	}
	close(fd);
	fd = -1;

	/* a packed dual image: the half for the inactive slot */
	img = buf;
	size = (size_t)sb.st_size;
	slot = 0;
	if (le32(buf) == PY32_CT_MAGIC) {
		uint32_t a_off = le32(buf + 12), a_len = le32(buf + 16);
		uint32_t b_off = le32(buf + 20), b_len = le32(buf + 24);
		if ((size_t)a_off + a_len > size || (size_t)b_off + b_len > size) {
			snprintf(errmsg, len, "dual image is truncated");
			rc = -EINVAL;
			goto out;
		}
		/* a retry, not one read: a TWI transient right after a slot power
		 * cycle must not fail the whole install (bench 2026-12-09) */
		if ((r = py32_fw_state_retry(&fw, 1000)) != 0) {
			snprintf(errmsg, len, "the bridge does not answer");
			rc = r;
			goto out;
		}
		if (fw.active == 'A') {
			img = buf + b_off;
			size = b_len;
		} else {
			img = buf + a_off;
			size = a_len;
		}
	}

	/* header: integrity is checked here as well as on the MCU */
	if (size < PY32_HDR_SIZE + 64 || le32(img) != PY32_IMG_MAGIC ||
	    (img[4] | (img[5] << 8)) != 1) {
		snprintf(errmsg, len, "not a PY32 slot image");
		rc = -EINVAL;
		goto out;
	}
	version = img[6];
	build = le32(img + 8);
	link = le32(img + 12);
	length = le32(img + 16);
	crc = le32(img + 20);
	if ((size_t)length + PY32_HDR_SIZE != size) {
		snprintf(errmsg, len, "image length field does not match the file");
		rc = -EINVAL;
		goto out;
	}
	if (crc32_buf(img, 24) != le32(img + 24)) {
		snprintf(errmsg, len, "image header is corrupt");
		rc = -EINVAL;
		goto out;
	}
	if (crc32_buf(img + PY32_HDR_SIZE, length) != crc) {
		snprintf(errmsg, len, "image payload is corrupt");
		rc = -EINVAL;
		goto out;
	}
	slot_base = (link == PY32_SLOT_A_BASE + PY32_HDR_SIZE) ? PY32_SLOT_A_BASE :
		    (link == PY32_SLOT_B_BASE + PY32_HDR_SIZE) ? PY32_SLOT_B_BASE : 0;
	if (!slot_base) {
		snprintf(errmsg, len, "image is not linked for a slot");
		rc = -EINVAL;
		goto out;
	}
	slot = slot_base == PY32_SLOT_A_BASE ? 'A' : 'B';

	if ((r = py32_fw_state_retry(&fw, 1000)) != 0) {
		snprintf(errmsg, len, "the bridge does not answer");
		rc = r;
		goto out;
	}
	target = fw.active == 'A' ? 'B' : 'A';	/* the inactive slot is the one written */
	if (slot != target) {
		snprintf(errmsg, len, "image is for slot %c but slot %c is the one to update (running %c)",
			 slot, target, fw.active);
		rc = -EINVAL;
		goto out;
	}
	/* Enter the bootloader with a settled module. A bootloader that is
	 * already running may still owe a reset (an abort sent a moment ago),
	 * which would land in the middle of the new session: settle it first. */
	if (fw.boot) {
		write_attr("ota_cmd", "abort", 5);
		if (py32_wait_app(0, 8000, &fw) != 0 &&
		    py32_fw_state_retry(&fw, 2000) != 0) {
			snprintf(errmsg, len, "the bridge does not answer");
			rc = -EIO;
			goto out;
		}
	}
	if (!fw.boot) {
		if (fw.version < PY32_FIRST_OTA_FW) {
			snprintf(errmsg, len, "firmware 0x%02x has no bootloader: flash it once over SWD",
				 fw.version);
			rc = -ENODEV;
			goto out;
		}
		if ((r = py32_ctl("stay")) != 0) {
			snprintf(errmsg, len, "cannot reach the bootloader (%s)", strerror(-r));
			rc = r;
			goto out;
		}
		if (wait_boot(5000) != 0) {
			snprintf(errmsg, len, "the bridge did not enter its bootloader");
			rc = -ETIMEDOUT;
			goto out;
		}
	}
	if (0) {
		snprintf(errmsg, len, "the bridge did not enter its bootloader");
		rc = -ETIMEDOUT;
		goto out;
	}
	if (cb)
		cb(arg, 2, "erasing");

	unsigned terase = 10;
	if (py32_ota_status(&ot) == 0 && ot.terase >= 1 && ot.terase <= 200)
		terase = ot.terase;
	snprintf(cmd, sizeof cmd, "begin %u %u", (unsigned)size, crc);
	if ((r = write_attr("ota_cmd", cmd, strlen(cmd))) != 0) {
		snprintf(errmsg, len, "bootloader rejected the begin command (%s)", strerror(-r));
		rc = r;
		goto out;
	}
	r = wait_ota(2, 3000, terase, &ot);	/* the driver already waited out most of the erase */
	if (r != 0) {
		snprintf(errmsg, len, "erase failed (%s)", r == 1 ? py32_ota_err_str(ot.error) : "timeout");
		rc = r == 1 ? -EIO : r;
		goto out;
	}

	pages = (size + PY32_PAGE_SIZE - 1) / PY32_PAGE_SIZE;
	for (i = 0; i < pages; i++) {
		if (cancel && *cancel) {
			write_attr("ota_cmd", "abort", 5);
			snprintf(errmsg, len, "cancelled");
			rc = -ECANCELED;
			goto out;
		}
		n = size - i * PY32_PAGE_SIZE;
		if (n > PY32_PAGE_SIZE)
			n = PY32_PAGE_SIZE;
		if ((r = write_attr("ota_data", img + i * PY32_PAGE_SIZE, n)) != 0 ||
		    (r = write_attr("ota_cmd", "flash", 5)) != 0) {
			snprintf(errmsg, len, "page %u of %u failed (%s)", (unsigned)i + 1, (unsigned)pages,
				 strerror(-r));
			write_attr("ota_cmd", "abort", 5);
			rc = r;
			goto out;
		}
		if (cb)
			cb(arg, 5 + (int)(85 * (i + 1) / pages), "writing");
	}
	if ((r = write_attr("ota_cmd", "finalize", 8)) != 0) {
		snprintf(errmsg, len, "finalize command failed (%s)", strerror(-r));
		rc = r;
		goto out;
	}
	r = wait_ota(4, 3000, POLL_MS, &ot);
	if (r != 0) {
		snprintf(errmsg, len, "the bootloader rejected the image (%s)",
			 r == 1 ? py32_ota_err_str(ot.error) : "timeout");
		rc = r == 1 ? -EIO : r;
		goto out;
	}
	if (cb)
		cb(arg, 93, "activating");
	if ((r = write_attr("ota_cmd", "activate", 8)) != 0) {
		snprintf(errmsg, len, "activate command failed (%s)", strerror(-r));
		rc = r;
		goto out;
	}

	/* The MCU resets and boots the new slot on trial. Success is the
	 * application confirming itself (10 s up); an image that dies is
	 * rolled back by the bootloader and shows up as the old version. */
	{
		int waited = 0, seen_new = 0;
		for (;;) {
			if (py32_fw_state(&fw) == 0 && !fw.boot) {
				if (fw.version == version) {
					seen_new = 1;
					if (!fw.trial)
						break;	/* confirmed by itself */
				} else if (seen_new || waited > 4000) {
					snprintf(errmsg, len, "rolled back: version 0x%02x is running again",
						 fw.version);
					rc = -EIO;
					goto out;
				}
			}
			if (waited >= 25000) {
				snprintf(errmsg, len, "the new firmware did not start");
				rc = -ETIMEDOUT;
				goto out;
			}
			usleep(250 * 1000);
			waited += 250;
		}
		if (fw.build != build) {
			snprintf(errmsg, len, "build %08x is running, the image says %08x", fw.build, build);
			rc = -EIO;
			goto out;
		}
	}
	if (cb)
		cb(arg, 100, "confirmed");
	rc = 0;
out:
	if (fd >= 0)
		close(fd);
	free(buf);
	return rc;
}
