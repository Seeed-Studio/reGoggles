/* samd21_ota — MODULE2 SAMD21 firmware OTA over /dev/i2c-1 (SPEC §6.3).
 * Daemon port of mcu/samd21-bridge/tools/samd21_ota.py: the same register
 * protocol (bootloader-served OTA block, REBOOT_CMD stay-boot entry, 128 B
 * chunks against a 256 B erase-row handshake, CRC-32 compare at FINALIZE,
 * ACTIVATE slot flip), with three product additions:
 *   - direct I2C_RDWR ioctls (no i2ctransfer subprocess per chunk)
 *   - the file installed is the module's firmware package (both slot
 *     images behind one header, tools/mkfw.py): the target slot is always
 *     the inactive one, chosen from FW_STATE, and that slot's image is
 *     taken from the package and its reset vector validated before BEGIN
 *     (slot images are position dependent, SPEC §6.1)
 *   - the kernel bridge driver is rebound after ACTIVATE so its cached
 *     version/shadows track the freshly booted image
 *   - a post-ACTIVATE handover self-test: the new app must enter the
 *     bootloader via 0xB0; a failed handover drives the bootloader's trial
 *     counter to roll back to the previous slot (SPEC §6.2/§6.3). Needs a
 *     bootloader of build 20261226 or later; skipped, not failed, on an
 *     older one
 *
 * Transactions follow SPEC §2.1: a register write is one write message;
 * a register read is a pointer write followed by a read in the same
 * I2C_RDWR. Zero-length writes are never issued (sunxi TWI defect,
 * SPEC §2.2).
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
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/i2c.h>		/* struct i2c_msg, I2C_M_RD */
#include <linux/i2c-dev.h>	/* I2C_RDWR */

#include "samd21_ota.h"

#define SAMD21_I2C_BUS	"/dev/i2c-1"
#define SAMD21_I2C_ADDR	0x21

/* Register map and flash layout mirror include/samd21_proto.h — the MCU
 * header is the single source of truth; keep these in step with it. */
#define RG_REG_VERSION		0x01
#define RG_REG_BUILD_ID		0x02	/* 4 B LE */
#define RG_REG_FW_STATE		0x06
#define RG_REG_BOOT_COUNT	0x08
#define RG_APP_PROTO_VERSION	0x23	/* app protocol this build installs   */
#define RG_APP_PROTO_MIN	0x21	/* oldest app accepted for handover    */
#define RG_BOOT_PROTO_VERSION	0x10
#define RG_FW_STATE_SLOT_A_OK	0x01
#define RG_FW_STATE_SLOT_B_OK	0x02
#define RG_FW_STATE_ACTIVE_B	0x04
#define RG_FW_STATE_IN_BOOT	0x08

#define RG_REG_OTA_STATE	0x40
#define RG_REG_OTA_TARGET	0x41
#define RG_REG_OTA_ERROR	0x43
#define RG_REG_OTA_OFFSET	0x44	/* 4 B LE */
#define RG_REG_OTA_SIZE		0x48	/* 4 B LE */
#define RG_REG_OTA_CMD		0x50
#define RG_REG_OTA_DATA		0x51
#define RG_REG_REBOOT_CMD	0x53
#define RG_REG_OTA_CRC_EXPECT	0x54	/* 4 B LE */
#define RG_OTA_CMD_BEGIN	1
#define RG_OTA_CMD_FINALIZE	2
#define RG_OTA_CMD_ABORT	3
#define RG_OTA_CMD_ACTIVATE	4
#define RG_OTA_ERR_CRC		4
#define RG_REBOOT_STAY_BOOT	0xB0

#define RG_SLOT_A_BASE	0x00006000u
#define RG_SLOT_B_BASE	0x00020000u
#define RG_SLOT_SIZE	0x0001A000u	/* 104 KB per slot (SPEC §6.1) */

/* The firmware package the host installs (tools/mkfw.py writes it), all
 * fields little endian: magic "S21D" u32, layout u16, header size u16,
 * build id u32, slot A image offset and length u32 x2, slot B the same,
 * CRC32 of the first 28 bytes u32; then the two images. */
#define RG_PKG_MAGIC	0x44313253u	/* "S21D" */
#define RG_PKG_LAYOUT	1u
#define RG_PKG_HDR_SIZE	32u

/* Wire's receive ring is 256 B and the register pointer costs one byte,
 * so a transaction carries at most 255 payload bytes. 128 fills one
 * erase row every two chunks. */
#define SAMD21_CHUNK	128
#define SAMD21_ROW	256
#define SAMD21_TOTAL_TIMEOUT_MS	300000
#define SAMD21_ROW_STALL_MS	3000
#define SAMD21_BOOT_WAIT_MS	15000
/* Bootloader build that boots the app back after a STAY_BOOT entry (its
 * self-test grace). An older bootloader serves OTA until the next reset:
 * asking it for the handover would only park the module there. */
#define SAMD21_BOOT_SELFTEST_BUILD	0x20261226u

static int fd = -1;

/* ── helpers ─────────────────────────────────────────────────── */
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

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

/* Package header: where the two slot images sit in the file. */
static int pkg_header(const uint8_t *h, size_t size, uint32_t *a_off,
		      uint32_t *a_len, uint32_t *b_off, uint32_t *b_len,
		      char *err, size_t errlen)
{
	if (size < RG_PKG_HDR_SIZE || le32(h) != RG_PKG_MAGIC) {
		snprintf(err, errlen, "not a SAMD21 firmware package");
		return -1;
	}
	if (le16(h + 4) != RG_PKG_LAYOUT || le16(h + 6) != RG_PKG_HDR_SIZE) {
		snprintf(err, errlen, "unsupported package layout");
		return -1;
	}
	if (crc32(h, 28) != le32(h + 28)) {
		snprintf(err, errlen, "package header is corrupt");
		return -1;
	}
	*a_off = le32(h + 12);
	*a_len = le32(h + 16);
	*b_off = le32(h + 20);
	*b_len = le32(h + 24);
	if (*a_len < 8 || *a_len > RG_SLOT_SIZE ||
	    *b_len < 8 || *b_len > RG_SLOT_SIZE ||
	    (size_t)*a_off + *a_len > size || (size_t)*b_off + *b_len > size) {
		snprintf(err, errlen,
			 "package truncated or a slot image over %u B",
			 (unsigned)RG_SLOT_SIZE);
		return -1;
	}
	return 0;
}

/* ── transport ───────────────────────────────────────────────── */
/* TWI1 is shared with the cameras and the bridge driver: the adapter
 * lock serializes transactions, but an individual ioctl can still fail
 * transiently. Three quick retries, then give up to the caller.
 * I2C_RDWR returns the number of messages transferred — success is
 * "all of them", not 0. */
static int rdwr(struct i2c_msg *msgs, int n)
{
	for (int attempt = 0; attempt < 3; attempt++) {
		if (ioctl(fd, I2C_RDWR, &((struct i2c_rdwr_ioctl_data){
					.msgs = msgs, .nmsgs = (__u32)n })) == n)
			return 0;
		if (attempt < 2)
			usleep(10000);
	}
	return -1;
}

static int reg_read(uint8_t reg, uint8_t *out, int n)
{
	uint8_t ptr = reg;
	struct i2c_msg m[2] = {
		{ .addr = SAMD21_I2C_ADDR, .flags = 0, .len = 1, .buf = &ptr },
		{ .addr = SAMD21_I2C_ADDR, .flags = I2C_M_RD, .len = (__u16)n,
		  .buf = out },
	};
	return rdwr(m, 2);
}

static int reg_write(uint8_t reg, const uint8_t *data, int n)
{
	uint8_t buf[1 + SAMD21_CHUNK];
	struct i2c_msg m = {
		.addr = SAMD21_I2C_ADDR, .flags = 0, .len = (__u16)(1 + n),
		.buf = buf,
	};
	buf[0] = reg;
	memcpy(buf + 1, data, (size_t)n);
	return rdwr(&m, 1);
}

static int reg_read_u32(uint8_t reg, uint32_t *out)
{
	uint8_t v[4];
	if (reg_read(reg, v, 4) != 0)
		return -1;
	*out = (uint32_t)v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16) |
	       ((uint32_t)v[3] << 24);
	return 0;
}

static int reg_write_u32(uint8_t reg, uint32_t v)
{
	uint8_t b[4] = {
		(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
		(uint8_t)(v >> 24),
	};
	return reg_write(reg, b, 4);
}

/* Poll VERSION until it equals `want`. A module reset makes the address
 * stop answering for tens of ms — read failures count as "not yet". */
static int wait_version(uint8_t want, int timeout_ms)
{
	long long deadline = now_ms() + timeout_ms;
	while (now_ms() < deadline) {
		uint8_t v;
		if (reg_read(RG_REG_VERSION, &v, 1) == 0 && v == want)
			return 0;
		usleep(20000);
	}
	return -1;
}

/* Post-activation handover self-test.
 *
 * The bootloader arms a trial counter on the newly activated slot. The app
 * proves its handover path by accepting STAY_BOOT and resetting; the
 * bootloader then clears the trial and (with no OTA session following)
 * boots the app back. A broken app cannot persist the flag: a STAY_BOOT
 * request only makes it reset, the bootloader's trial counter advances, and
 * after bootlimit boots the bootloader rolls back to the previous slot.
 */
static int samd21_selftest(uint8_t target, char *err, size_t errlen)
{
	int attempt;
	uint8_t fw;

	/* The caller has already waited for the new app and its active slot. */
	for (attempt = 0; attempt < 6; attempt++) {
		if (reg_write(RG_REG_REBOOT_CMD,
			      (const uint8_t[]){ RG_REBOOT_STAY_BOOT }, 1) != 0) {
			snprintf(err, errlen, "selftest: stay-boot request failed");
			return -1;
		}

		if (wait_version(RG_BOOT_PROTO_VERSION, 3000) == 0) {
			/* Handover works. The bootloader has no OTA session;
			 * its self-test grace period boots the app back. */
			if (wait_version(RG_APP_PROTO_VERSION, 12000) != 0) {
				snprintf(err, errlen,
					 "selftest: app did not return after handover");
				return -1;
			}
			return 0;
		}

		/* No bootloader: the app reset but could not persist the flag.
		 * Wait for it to come back, then see whether the trial expired. */
		if (wait_version(RG_APP_PROTO_VERSION, 6000) != 0) {
			snprintf(err, errlen,
				 "selftest: module lost after handover attempt %d",
				 attempt + 1);
			return -1;
		}
		if (reg_read(RG_REG_FW_STATE, &fw, 1) != 0) {
			snprintf(err, errlen, "selftest: FW_STATE read failed");
			return -1;
		}
		if (!!(fw & RG_FW_STATE_ACTIVE_B) != !!target) {
			snprintf(err, errlen,
				 "selftest failed; bootloader rolled back to slot %c",
				 (fw & RG_FW_STATE_ACTIVE_B) ? 'B' : 'A');
			return -1;
		}
	}

	snprintf(err, errlen,
		 "selftest failed; module still on slot %c (SWD may be needed)",
		 target ? 'B' : 'A');
	return -1;
}

/* ── public: query / presence ────────────────────────────────── */
static int bus_open(void)
{
	if (fd < 0)
		fd = open(SAMD21_I2C_BUS, O_RDWR);
	return fd;
}

static void bus_close(void)
{
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
}

int samd21_ota_present(void)
{
	uint8_t v;
	if (access(SAMD21_I2C_BUS, R_OK | W_OK) != 0 || bus_open() < 0)
		return 0;
	int rc = reg_read(RG_REG_VERSION, &v, 1);
	return rc == 0 && (v == RG_BOOT_PROTO_VERSION || v >= RG_APP_PROTO_MIN);
}

int samd21_ota_query(struct samd21_ota_info *q)
{
	uint8_t v[7];
	int rc;

	if (bus_open() < 0)
		return -1;
	rc = reg_read(RG_REG_VERSION, v, 1);
	if (rc != 0) {
		bus_close();
		return -1;
	}
	memset(q, 0, sizeof(*q));
	q->version = v[0];
	if (reg_read(RG_REG_FW_STATE, v, 1) == 0)
		q->fw_state = v[0];
	if (reg_read(RG_REG_BOOT_COUNT, v, 1) == 0)
		q->boot_count = v[0];
	uint8_t id[4];
	if (reg_read(RG_REG_BUILD_ID, id, 4) == 0)
		q->build_id = (uint32_t)id[0] | ((uint32_t)id[1] << 8) |
			      ((uint32_t)id[2] << 16) | ((uint32_t)id[3] << 24);
	bus_close();
	return 0;
}

void samd21_ota_fw_version(char *out, size_t len)
{
	char line[64];
	FILE *f;

	out[0] = '\0';
	/* driver-cached values: no bus traffic, valid also mid-install */
	f = fopen("/sys/bus/i2c/devices/1-0021/version", "r");
	if (!f)
		return;
	if (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		snprintf(out, len, "v%s", line);
	}
	fclose(f);
	f = fopen("/sys/bus/i2c/devices/1-0021/build_id", "r");
	if (!f)
		return;
	if (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		snprintf(out + strlen(out), len - strlen(out), " build %s", line);
	}
	fclose(f);
}

/* ── install ─────────────────────────────────────────────────── */
#define DRV_UNBIND "/sys/bus/i2c/drivers/samd21-bridge/unbind"
#define DRV_BIND	"/sys/bus/i2c/drivers/samd21-bridge/bind"

/* After ACTIVATE the module reboots into the new image; the bridge
 * driver's cached version/dir/out shadows predate that reset. A rebind
 * re-runs probe. Best effort: a missing driver node just skips it. */
static int driver_rebind(void)
{
	int u = open(DRV_UNBIND, O_WRONLY);
	int n;

	if (u < 0)
		return -1;
	n = (int)write(u, "1-0021", 6);
	close(u);
	if (n != 6)
		return -1;
	usleep(200000);
	int b = open(DRV_BIND, O_WRONLY);
	if (b < 0)
		return -1;
	n = (int)write(b, "1-0021", 6);
	close(b);
	return n == 6 ? 0 : -1;
}

int samd21_ota_install(const char *path, samd21_ota_progress progress,
		       void *cb_arg, const volatile int *cancel, char *err,
		       size_t errlen)
{
	struct stat st;
	uint8_t *img = NULL, hdr[RG_PKG_HDR_SIZE];
	size_t img_len = 0;
	int file = -1, rc = -1;
	int target;
	int selftest = 0;
	uint32_t slot_lo, slot_hi;
	uint32_t a_off, a_len, b_off, b_len;

	err[0] = '\0';

	/* The file is the firmware package; its header is checked before the
	 * module is touched, the chosen slot's image before the handover. */
	file = open(path, O_RDONLY);
	if (file < 0 || fstat(file, &st) != 0 ||
	    st.st_size < (off_t)RG_PKG_HDR_SIZE) {
		snprintf(err, errlen, "cannot read the firmware package");
		goto out;
	}
	if (read(file, hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr) ||
	    pkg_header(hdr, (size_t)st.st_size, &a_off, &a_len, &b_off, &b_len,
		       err, errlen) != 0)
		goto out;

	if (bus_open() < 0) {
		snprintf(err, errlen, "cannot open %s", SAMD21_I2C_BUS);
		goto out;
	}
	if (progress)
		progress(cb_arg, 0, "query");

	/* Target = the inactive slot (A/B images are position dependent; the
	 * bootloader would refuse a mismatched one anyway). FW_STATE is
	 * answered by BOTH the app and the bootloader, so the target is
	 * known — and the image's vector validated — BEFORE the module is
	 * asked to enter the bootloader: a wrong image must be rejected
	 * without bouncing the module out of the application. */
	{
		uint8_t ver, fw;
		if (reg_read(RG_REG_VERSION, &ver, 1) != 0) {
			snprintf(err, errlen, "module not answering at 0x%02x",
				 SAMD21_I2C_ADDR);
			goto out;
		}
		if (ver != RG_BOOT_PROTO_VERSION && ver < RG_APP_PROTO_MIN) {
			snprintf(err, errlen, "unknown module VERSION 0x%02x", ver);
			goto out;
		}
		if (reg_read(RG_REG_FW_STATE, &fw, 1) != 0) {
			snprintf(err, errlen, "module lost before the handover");
			goto out;
		}
		target = (fw & RG_FW_STATE_ACTIVE_B) ? 0 : 1;

		slot_lo = target ? RG_SLOT_B_BASE : RG_SLOT_A_BASE;
		slot_hi = slot_lo + RG_SLOT_SIZE;

		img_len = target ? b_len : a_len;
		img = malloc(img_len);
		if (!img) {
			snprintf(err, errlen, "out of memory");
			goto out;
		}
		{
			size_t got = 0;
			off_t rec = (off_t)(target ? b_off : a_off);

			while (got < img_len) {
				ssize_t n = pread(file, img + got, img_len - got,
						  rec + (off_t)got);
				if (n <= 0)
					break;
				got += (size_t)n;
			}
			if (got != img_len) {
				snprintf(err, errlen, "short read on %s", path);
				goto out;
			}
		}
		uint32_t sp = le32(img);
		uint32_t pc = le32(img + 4);

		/* 0x20008000 is the legal top-of-SRAM stack pointer for the G18 */
		if (sp < 0x20000000u || sp > 0x20008000u) {
			snprintf(err, errlen, "bad initial SP %08x (not SRAM)", sp);
			goto out;
		}
		if (pc < slot_lo || pc >= slot_hi) {
			snprintf(err, errlen,
				 "image reset vector %08x outside target slot %c",
				 pc, target ? 'B' : 'A');
			goto out;
		}

		/* Hand the module over to the bootloader (0x53=0xB0), unless it
		 * is already serving OTA (a previous failed install left it
		 * there). Nothing touched the metadata between the target pick
		 * and this reset. */
		if (ver != RG_BOOT_PROTO_VERSION) {
			if (reg_write(RG_REG_REBOOT_CMD,
				      (const uint8_t[]){ RG_REBOOT_STAY_BOOT },
				      1) != 0) {
				snprintf(err, errlen, "stay-boot request failed");
				goto out;
			}
		}
	}
	close(file);
	file = -1;
	if (wait_version(RG_BOOT_PROTO_VERSION, 10000) != 0) {
		snprintf(err, errlen, "bootloader never took over");
		goto out;
	}
	{
		uint32_t boot_build = 0;

		if (reg_read_u32(RG_REG_BUILD_ID, &boot_build) != 0)
			boot_build = 0;
		selftest = boot_build >= SAMD21_BOOT_SELFTEST_BUILD;
	}

	if (progress)
		progress(cb_arg, 0, "begin");
	if (reg_write(RG_REG_OTA_TARGET, (const uint8_t[]){ (uint8_t)target }, 1) != 0 ||
	    reg_write(RG_REG_OTA_CMD, (const uint8_t[]){ RG_OTA_CMD_BEGIN }, 1) != 0 ||
	    reg_write_u32(RG_REG_OTA_SIZE, (uint32_t)img_len) != 0 ||
	    reg_write_u32(RG_REG_OTA_CRC_EXPECT, crc32(img, img_len)) != 0) {
		snprintf(err, errlen, "OTA BEGIN sequence failed");
		goto out;
	}

	/* Stream: two chunks per erase row, then wait for OTA_OFFSET to
	 * advance (the bootloader flushes from its main loop, never the
	 * I2C ISR). */
	{
		long long deadline = now_ms() + SAMD21_TOTAL_TIMEOUT_MS;
		size_t sent = 0;
		if (progress)
			progress(cb_arg, 0, "upload");
		while (sent < img_len) {
			size_t n = img_len - sent < SAMD21_CHUNK ?
				   img_len - sent : SAMD21_CHUNK;
			if (cancel && *cancel) {
				reg_write(RG_REG_OTA_CMD,
					  (const uint8_t[]){ RG_OTA_CMD_ABORT },
					  1);
				snprintf(err, errlen, "cancelled");
				goto out;
			}
			if (reg_write(RG_REG_OTA_DATA, img + sent, (int)n) != 0) {
				snprintf(err, errlen, "data write failed at %u",
					 (unsigned)sent);
				goto out;
			}
			sent += n;
			if (sent % SAMD21_ROW == 0) {
				long long row_deadline = now_ms() +
							 SAMD21_ROW_STALL_MS;
				uint32_t off = 0;
				for (;;) {
					if (reg_read_u32(RG_REG_OTA_OFFSET, &off) == 0 &&
					    off >= (uint32_t)sent)
						break;
					if (now_ms() > row_deadline) {
						snprintf(err, errlen,
							 "row stalled at %u (off %u)",
							 (unsigned)sent, off);
						goto out;
					}
					if (now_ms() > deadline) {
						snprintf(err, errlen,
							 "install timed out");
						goto out;
					}
					usleep(5000);
				}
				if (progress)
					progress(cb_arg,
						 (int)(sent * 100 / img_len),
						 "upload");
			}
		}
	}

	if (progress)
		progress(cb_arg, 99, "finalize");
	if (reg_write(RG_REG_OTA_CMD, (const uint8_t[]){ RG_OTA_CMD_FINALIZE },
		      1) != 0) {
		snprintf(err, errlen, "FINALIZE write failed");
		goto out;
	}
	{
		uint8_t state = 0, oerr = 0;
		if (reg_read(RG_REG_OTA_STATE, &state, 1) != 0 ||
		    reg_read(RG_REG_OTA_ERROR, &oerr, 1) != 0 ||
		    state != 0x04 || oerr != 0) {
			snprintf(err, errlen,
				 "FINALIZE rejected: state=0x%02x err=0x%02x",
				 state, oerr);
			goto out;
		}
	}

	if (progress)
		progress(cb_arg, 100, "activate");
	if (reg_write(RG_REG_OTA_CMD, (const uint8_t[]){ RG_OTA_CMD_ACTIVATE },
		      1) != 0) {
		snprintf(err, errlen, "ACTIVATE write failed");
		goto out;
	}
	/* The module reboots into the new image; tolerate the dead window. */
	{
		uint8_t ver = 0, fw = 0;
		long long deadline = now_ms() + SAMD21_BOOT_WAIT_MS;
		while (now_ms() < deadline) {
			if (reg_read(RG_REG_VERSION, &ver, 1) == 0 &&
			    ver >= RG_APP_PROTO_VERSION &&
			    reg_read(RG_REG_FW_STATE, &fw, 1) == 0)
				break;
			usleep(20000);
		}
		if (ver < RG_APP_PROTO_VERSION) {
			snprintf(err, errlen, "new image never came up");
			goto out;
		}
		uint8_t active_b = fw & RG_FW_STATE_ACTIVE_B;
		if (!!active_b != !!target) {
			snprintf(err, errlen,
				 "image up but active slot is %c (FW_STATE 0x%02x)",
				 active_b ? 'B' : 'A', fw);
			goto out;
		}
	}

	if (selftest) {
		if (progress)
			progress(cb_arg, 99, "selftest");
		if (samd21_selftest((uint8_t)target, err, errlen) != 0)
			goto out;
	}

	if (progress)
		progress(cb_arg, 100, "rebind");
	if (driver_rebind() != 0)
		/* non-fatal: probe re-runs on the next module event anyway */
		snprintf(err, errlen, "note: driver rebind skipped");
	else
		err[0] = '\0';

	rc = 0;
out:
	if (file >= 0)
		close(file);
	free(img);
	bus_close();
	return rc;
}
