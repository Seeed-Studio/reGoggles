#ifndef PY32_OTA_H
#define PY32_OTA_H

/*
 * PY32 camera-2 bridge: image format and the upgrade through the kernel
 * driver's sysfs (bsp/drivers/misc/py32-i2c-bridge: ota_cmd / ota_data /
 * ctl / fw_state / ota_status). The numbers mirror
 * mcu/py32-i2c-proxy/src/py32_proto.h — setup.sh compares the shared ones.
 * The driver owns the mailbox: it serializes with the camera's own traffic
 * and keeps the bus quiet while the MCU works on flash.
 */
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define PY32_SYS_DIR	"/sys/bus/i2c/devices/1-0011"

#define PY32_HDR_SIZE	256u		/* header page; the app links at slot base + this */
#define PY32_PAGE_SIZE	128u
#define PY32_SLOT_A_BASE 0x08002000u
#define PY32_SLOT_B_BASE 0x08008000u
#define PY32_SLOT_SIZE	0x6000u
#define PY32_IMG_MAGIC	0x50593349u	/* "I3YP" */
#define PY32_CT_MAGIC	0x50593344u	/* the packed dual image */
#define PY32_CT_HDR_SIZE 28u
#define PY32_BOOT_VERSION 0x10u
#define PY32_FIRST_OTA_FW 0x50u		/* fw 0x4C has no bootloader */
#define PY32_IMG_MAX_BYTES (2u * PY32_SLOT_SIZE)	/* a dual image file */

struct py32_fw {			/* fw_state */
	int boot;			/* the MCU is in its bootloader */
	unsigned version, build, strikes, cause;
	int a_valid, b_valid, trial;
	char active;			/* 'A' | 'B' */
};

struct py32_ota_st {			/* ota_status: bootloader only */
	unsigned state, error, offset, buflen, tflash, terase;
};

const char *py32_ota_err_str(unsigned err);

int py32_fw_state(struct py32_fw *st);		/* 0, or -errno when it does not answer */
int py32_chip_id(char *out, size_t len);		/* firmware 0x53 on */
int py32_fw_state_retry(struct py32_fw *st, int timeout_ms);
int py32_ota_status(struct py32_ota_st *st);
int py32_ctl(const char *cmd);			/* stay | confirm | rollback | reset */
int py32_wait_app(unsigned version, int timeout_ms, struct py32_fw *st);
int py32_abort_idle(void);			/* in the bootloader and nobody owns a session: back to the app */
int py32_image_ids(const char *path, unsigned *version, unsigned *build);

typedef void (*py32_progress_cb)(void *arg, int pct, const char *stage);

/*
 * The whole upgrade from a slot image or a packed dual image (the half for
 * the inactive slot is picked). Progress through cb (may be NULL), *cancel
 * is honoured between pages. Returns 0 once the new application runs and is
 * confirmed; on failure *errmsg names the reason (the bootloader's own
 * error words among them) and the active slot is left untouched.
 */
int py32_upgrade(const char *path, volatile int *cancel, py32_progress_cb cb,
		 void *arg, char *errmsg, size_t len);

#endif
