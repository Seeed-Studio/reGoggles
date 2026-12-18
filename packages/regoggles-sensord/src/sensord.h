/* sensord — shared types across the service modules.
 * Contract: docs/api/objects/sensor.md (regoggles.sensor). */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

#define MAX_IMUS 2
#define ODR_MAX_HZ 960

/* Per-IMU calibration (calib partition).
 * bias in g / dps, scale is a multiplier around 1.0. */
struct imu_calib {
	int valid;
	double accel_bias[3];
	double accel_scale;
	double gyro_bias[3];
	double gyro_scale;
	char rig_id[64];
	char date[16];
};

/* Runtime IIO topology (discovered at startup by sensord.c) */
struct imu_dev {
	int present;
	char i2c_addr[8];           /* "006b" or "006a" */
	char gyro_path[256];        /* /sys/bus/iio/devices/iio:deviceN */
	char accel_path[256];
	char accel_dev[32];         /* "iio:deviceN" of the accel child */
	char gyro_dev[32];
	double accel_scale;         /* g per LSB */
	double gyro_scale;          /* dps per LSB */
	struct imu_calib calib;
};

extern struct imu_dev imus[MAX_IMUS];
extern struct ubus_context *ctx;

/* Dedicated event buffer (kept separate from the method-reply buffer).
 * Usage: blob_buf_init(&evt_b, 0); blobmsg_add_*(&evt_b, ...);
 *         ubus_send_event(ctx, "sensor.imu.tap", evt_b.head); */
extern struct blob_buf evt_b;

/* Wait (≤ 2 s) until the IMU samples again: right after its slot is
 * power-cycled the chip is re-initializing and the raw reads answer 0.
 * 0 = samples flow, -1 = still dead. */
int imu_wait_ready(int imu);

/* Re-resolve both IMUs' iio devices by I2C address (presence follows): the
 * chips are re-bound when extension slot 1 changes power and take whatever
 * iio:deviceN index is free, so a cached index could read the other IMU. */
void iio_refresh(void);

#define MODULE_IMU 1   /* the IMU on the camera module (0x6a); 0 = the body IMU */

/* Extension slot 1 (the module IMU's rail) changed power: status as sysd
 * names it (0 absent, 1 present_off, 2 present_on). Down ends the module
 * IMU's live streams and records, up re-resolves the devices. */
void sensord_module_event(int status);

/* Apply the loaded calibration to a scaled reading (chip units). */
double calib_adjust(const struct imu_calib *c, double v, int axis,
		    int is_gyro);
