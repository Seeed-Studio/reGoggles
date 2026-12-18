#ifndef RG_WQ_OTA_H
#define RG_WQ_OTA_H
#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

/* WQ companion firmware OTA over /dev/wq_ota (see wq_ota.c). */

struct wq_ota_info {
	int result;                    /* WQ result code of the query */
	uint32_t transfer_id;          /* 0 = no session */
	uint32_t durable_offset;       /* bytes the WQ has made durable */
	uint32_t space_size;
	uint32_t image_crc32;
	uint32_t max_fragment_len;
	uint32_t max_pages_per_batch;
	uint32_t state;                /* 0 idle, 1 in progress, 2 committed */
	uint32_t ack_class;
	uint32_t secure_ota;
	uint32_t expected_fragment_index;
};

/* /dev/wq_ota exists (the wq7036 driver's OTA passthrough). */
int wq_ota_present(void);

/* Read-only OTA_QUERY. 0 = answered, -1 = no answer. */
int wq_ota_query(struct wq_ota_info *q);

/* SYS_RESET: the WQ reboots and, being the board's power authority, takes
 * the V881 down with it. 0 = it answered, -1 = it did not. */
int wq_ota_reset(void);

/* Current WQ build stamp from the driver ("" when unknown). */
void wq_ota_fw_version(char *out, size_t len);

typedef void (*wq_ota_progress)(void *cb_arg, int pct, const char *stage);

/* Upload + commit an inner FOTA image (magic 0xABCD6543). Returns
 * 0 = committed (staged: it runs after the next wq_ota_reset),
 * 1 = already committed since the WQ's last reset (staged the same way),
 * -1 = failed, `err` says why. Between batches `progress` is called. */
int wq_ota_install(const char *path, wq_ota_progress progress, void *cb_arg,
		   const volatile int *cancel, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
#endif
