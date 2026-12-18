/* calib — per-IMU calibration storage on the calib partition
 * (dedicated keydata partition, survives reflash).
 * File format is a single fixed-key JSON line — no JSON library ships in
 * the image, so both writer and parser are hand-rolled for EXACTLY these
 * keys:
 *   {"accel_bias":[x,y,z],"accel_scale":s,"gyro_bias":[x,y,z],
 *    "gyro_scale":s,"rig_id":"...","date":"YYYY-MM-DD"}
 */
#pragma once
#include "sensord.h"

int calib_available(void);          /* /calib mounted and writable */
const char *calib_path(int imu);    /* /calib/imu<imu>.json */

/* Reload from disk into imus[imu].calib (valid=0 when absent). */
void calib_load(int imu);

/* Persist imus[imu].calib atomically (tmp + rename). 0 on success. */
int calib_store(int imu);

/* Parse a params blobmsg table (sensor.calib.apply) into *out.
 * 0 on success, -1 on shape error. */
int calib_parse_params(struct blob_attr *params, struct imu_calib *out);
