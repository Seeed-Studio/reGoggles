#ifndef RG_SAMD21_OTA_H
#define RG_SAMD21_OTA_H
#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

/* MODULE2 SAMD21 firmware OTA over /dev/i2c-1 (see samd21_ota.c). */

struct samd21_ota_info {
	uint8_t version;      /* app protocol (>= 0x21; this build installs 0x23) or RG_BOOT_PROTO_VERSION (0x10) */
	uint8_t fw_state;     /* b0 slot A ok, b1 slot B ok, b2 active=B, b3 in bootloader */
	uint8_t boot_count;
	uint32_t build_id;
};

/* /dev/i2c-1 exists and the module answers at 0x21. */
int samd21_ota_present(void);

/* Live register query. 0 = answered, -1 = no answer. */
int samd21_ota_query(struct samd21_ota_info *q);

/* Module firmware string ("v2.1 build 20261208"), from the driver's cached
 * sysfs — no bus traffic. "" when unknown. */
void samd21_ota_fw_version(char *out, size_t len);

typedef void (*samd21_ota_progress)(void *cb_arg, int pct, const char *stage);

/* Install the module's firmware package (both slot images behind one
 * header): the INACTIVE slot's image is taken from it and activated.
 * Returns
 * 0 = installed and running, -1 = failed (`err` says why). `progress`
 * runs on the caller's thread between stages; `cancel` is polled
 * between chunks (an abort is sent to the bootloader before giving up). */
int samd21_ota_install(const char *path, samd21_ota_progress progress,
		       void *cb_arg, const volatile int *cancel, char *err,
		       size_t errlen);

#ifdef __cplusplus
}
#endif
#endif
