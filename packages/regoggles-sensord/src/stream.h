/* stream — sensor.stream.start/stop: IIO buffered capture merged across
 * the accel/gyro child devices, delivered over a UDS in the frame-sync
 * envelope (docs/guides/imu.md). One lease per IMU.
 *
 * Wire per datagram: 20-byte rg_sync_hdr + N × 14-byte record
 * {gyro s16le[3], accel s16le[3], temp s16le} (capability manifest,
 * stream_id 3). Records are LSB units — consumers apply chip scale (and
 * calibration, from calib.status). */
#pragma once
#include <stdint.h>
#include <libubox/uloop.h>
#include "ring.h"
#include "detect.h"

/* exactly 20 bytes, packed */
struct rg_sync_hdr {
	uint8_t  magic;        /* 0x52 'R' */
	uint8_t  version;      /* 1 */
	uint16_t stream_id;    /* 3 = imu (manifest) */
	uint32_t seq;          /* per-stream datagram counter */
	uint32_t frame_index;  /* XVS counter; 0xFFFFFFFF = unassigned */
	uint64_t ts_device_ns; /* CLOCK_BOOTTIME of the first record */
} __attribute__((packed));

/* 0 on success with reply fields added to *reply:
 *   session_id, uds_path, sample_fmt{gyro,accel,temp}
 * ubus error code otherwise (INVALID_ARGUMENT: bad args or that IMU
 * already streaming; NOT_SUPPORTED: buffering unavailable; NOT_FOUND: no
 * such IMU). */
int stream_start(int imu, int odr_hz, int duration_s, struct blob_buf *reply);

/* 0 + *delivered on success; UBUS_STATUS_NOT_FOUND otherwise. */
int stream_stop(int session_id, uint64_t *delivered);

/* One lease per IMU: record and stream exclude each other.
 * 0 on success with reply fields added to *reply:
 *   session_id, file, odr_hz, format "rgimu1"
 * ubus error code otherwise (same codes as stream_start; NOT_FOUND: the
 * session dir does not exist). The file is <dir>/imu<id>.rgimu, .rgimu v1
 * (docs/reference/formats/rgimu.md): a block per odr rows, or per second
 * while samples keep coming, sealed by rec_tick; each row = its own
 * boottime ns + {gx,gy,gz,ax,ay,az,temp} s16. */
int record_start(int imu, int odr_hz, const char *dir, struct blob_buf *reply);

/* 0 with file, odr_hz, rows, blocks, bytes (+ error when a write failed);
 * NOT_FOUND when that IMU is not recording. */
int record_stop(int imu, struct blob_buf *reply);
int record_status(struct blob_buf *reply);   /* recordings[{id, ...}] */

int stream_active(void);
void stream_boot_reset(void);     /* buffers a dead instance left enabled */
void stream_shutdown_all(void);   /* called from main on exit */
/* End every live stream and record; the .rgimu sinks seal. */
void stream_stop_all(const char *reason);
/* The same for one IMU only (extension slot power loss ends the module
 * IMU's sessions; the body IMU keeps running). */
void stream_stop_imu(int imu, const char *reason);
