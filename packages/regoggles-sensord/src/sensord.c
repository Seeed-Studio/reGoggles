/* sensord — reGoggles V881 sensor service.
 * Registers ubus object regoggles.sensor (contract: docs/api/objects/sensor.md).
 * Modules: ring.c (bounded backlog), stream.c (IIO buffered capture → UDS
 * envelope), detect.c (software tap/freefall/orientation), calib.c
 * (calib-partition storage). This file: discovery, one-shot reads,
 * calibration methods, sync status, registration.
 *
 * At startup, sets every lsm6dsv IIO device's current_timestamp_clock to
 * "boottime" (kernel default is CLOCK_REALTIME — wrong for our envelope).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <time.h>
#include <stdarg.h>
#include <math.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <regoggles_version.h>

#include "sensord.h"
#include "calib.h"
#include "stream.h"

#define IIO_BASE "/sys/bus/iio/devices"

struct imu_dev imus[MAX_IMUS];
struct ubus_context *ctx;      /* extern in sensord.h: detect.c, stream.c */
static struct blob_buf b;      /* method replies */
struct blob_buf evt_b;         /* event payloads (detect.c, stream.c) */

enum { READ_ID, READ_AXES, __READ_MAX };
static const struct blobmsg_policy read_policy[] = {
	[READ_ID]   = { .name = "id",   .type = BLOBMSG_TYPE_INT32 },
	[READ_AXES] = { .name = "axes", .type = BLOBMSG_TYPE_STRING },
};

/* ── sysfs helpers ───────────────────────────────────────────── */

static double read_num(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return 0;
	double v = 0;
	fscanf(f, "%lf", &v);
	fclose(f);
	return v;
}

static double read_num_fmt(const char *fmt, ...)
{
	char path[300];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(path, sizeof(path), fmt, ap);
	va_end(ap);
	return read_num(path);
}

static void read_sysfs_str(const char *dir, const char *file,
			   char *out, size_t len)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s", dir, file);
	FILE *f = fopen(p, "r");
	if (!f) { out[0] = '\0'; return; }
	if (!fgets(out, len, f)) out[0] = '\0';
	fclose(f);
	out[strcspn(out, "\r\n")] = '\0';
}

/* ── sysfs plumbing (shared with stream.c semantics) ────────── */
static int wsysfs(const char *path, const char *file, const char *val)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s", path, file);
	FILE *f = fopen(p, "w");
	if (!f)
		return -1;
	fprintf(f, "%s", val);
	return fclose(f) ? -1 : 0;     /* a refused write only shows here */
}

static int rsysfs_int(const char *path, const char *file, int *out)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s", path, file);
	FILE *f = fopen(p, "r");
	if (!f)
		return -1;
	int v = -1;
	if (fscanf(f, "%d", &v) != 1)
		v = -1;
	fclose(f);
	*out = v;
	return v < 0 ? -1 : 0;
}

/* ── IIO discovery ───────────────────────────────────────────── */

/* Both IMUs, by I2C address. Run again whenever extension slot 1 (the
 * module IMU's rail) changes: sysd re-binds the chip there and an iio
 * device takes the lowest free index at probe, so a cached iio:deviceN
 * could read the other IMU. Also re-applies the timestamp clock, which a
 * re-probed chip loses. */
void iio_refresh(void)
{
	/* SENSORD_IIO_BASE: host integration tests point this at a fake
	 * sysfs tree (device paths are otherwise read-only /sys). */
	const char *base_dir = getenv("SENSORD_IIO_BASE");
	const char *iio_base = base_dir ? base_dir : IIO_BASE;

	for (int i = 0; i < MAX_IMUS; i++) {
		imus[i].present = 0;
		imus[i].accel_path[0] = imus[i].gyro_path[0] = '\0';
		imus[i].accel_dev[0] = imus[i].gyro_dev[0] = '\0';
		imus[i].accel_scale = imus[i].gyro_scale = 0;
	}
	DIR *d = opendir(iio_base);
	if (!d) return;

	struct dirent *ent;
	while ((ent = readdir(d))) {
		if (strncmp(ent->d_name, "iio:device", 10) != 0)
			continue;

		char path[256], name[64];
		snprintf(path, sizeof(path), "%s/%s", iio_base, ent->d_name);
		read_sysfs_str(path, "name", name, sizeof(name));

		/* I2C address from parent path: resolve the iio:deviceN
		 * symlink → .../i2c-2/2-006b/iio:deviceN */
		char full[PATH_MAX];   /* realpath requires PATH_MAX-sized buf */
		if (!realpath(path, full))
			continue;

		/* Find the I2C address component: "/2-006b" or "/2-006a" */
		int idx = -1;
		if (strstr(full, "/2-006b/"))
			idx = 0;
		else if (strstr(full, "/2-006a/"))
			idx = 1;
		if (idx < 0)
			continue;

		snprintf(imus[idx].i2c_addr, sizeof(imus[idx].i2c_addr),
			 "%s", strstr(full, "/2-00") + 4);

		if (strstr(name, "gyro")) {
			snprintf(imus[idx].gyro_path,
				 sizeof(imus[idx].gyro_path), "%s", path);
			snprintf(imus[idx].gyro_dev,
				 sizeof(imus[idx].gyro_dev), "%s",
				 ent->d_name);
			/* IIO SI units on EVT2 (verified): in_anglvel_scale is
			 * rad/s per LSB — convert to dps for the contract */
			imus[idx].gyro_scale =
				read_num_fmt("%s/in_anglvel_scale", path)
				* 57.29577951308232;
		} else if (strstr(name, "accel")) {
			snprintf(imus[idx].accel_path,
				 sizeof(imus[idx].accel_path), "%s", path);
			snprintf(imus[idx].accel_dev,
				 sizeof(imus[idx].accel_dev), "%s",
				 ent->d_name);
			/* in_accel_scale is m/s^2 per LSB — convert to g */
			imus[idx].accel_scale =
				read_num_fmt("%s/in_accel_scale", path)
				/ 9.806650;
		} else if (strstr(name, "lsm6dsv")) {
			/* our clean-room driver exposes ONE combined device
			 * per chip (accel + anglvel channels together) */
			snprintf(imus[idx].accel_path,
				 sizeof(imus[idx].accel_path), "%s", path);
			snprintf(imus[idx].accel_dev,
				 sizeof(imus[idx].accel_dev), "%s",
				 ent->d_name);
			imus[idx].accel_scale =
				read_num_fmt("%s/in_accel_scale", path)
				/ 9.806650;
			snprintf(imus[idx].gyro_path,
				 sizeof(imus[idx].gyro_path), "%s", path);
			snprintf(imus[idx].gyro_dev,
				 sizeof(imus[idx].gyro_dev), "%s",
				 ent->d_name);
			imus[idx].gyro_scale =
				read_num_fmt("%s/in_anglvel_scale", path)
				* 57.29577951308232;
		}

		imus[idx].present = 1;
	}
	closedir(d);

	/* Set IIO clock to boottime (default CLOCK_REALTIME is wrong) */
	for (int i = 0; i < MAX_IMUS; i++) {
		if (!imus[i].present) continue;
		const char *dirs[] = { imus[i].gyro_path, imus[i].accel_path };
		for (int j = 0; j < 2; j++) {
			char p[300];
			snprintf(p, sizeof(p), "%s/current_timestamp_clock",
				 dirs[j]);
			FILE *f = fopen(p, "w");
			if (f) { fprintf(f, "boottime\n"); fclose(f); }
		}
	}
}

/* ── extension slot 1 (the module IMU's rail) ────────────────── */

/* sysd un-binds the module IMU (0x6a = imu-1) with the slot's power; the
 * body IMU is on an always-on rail and keeps running. A chip that is gone
 * never delivers another sample, so imu-1's live streams and records end
 * here (the files seal in session_teardown) and the device is re-resolved
 * on the way up — imu_wait_ready() covers the ~1 s until the chip answers. */
void sensord_module_event(int status)
{
	if (status == 2) {
		iio_refresh();
		return;
	}
	stream_stop_imu(MODULE_IMU, status == 0 ? "module-removed" : "module-power-off");
	iio_refresh();
}

enum { ME_STATUS, __ME_MAX };
static const struct blobmsg_policy module_policy[] = {
	[ME_STATUS] = { .name = "status", .type = BLOBMSG_TYPE_STRING },
};

static void module_recv(struct ubus_context *c, struct ubus_event_handler *ev,
			const char *type, struct blob_attr *msg)
{
	struct blob_attr *tb[__ME_MAX];
	const char *st;

	blobmsg_parse(module_policy, __ME_MAX, tb, blob_data(msg), blob_len(msg));
	st = tb[ME_STATUS] ? blobmsg_get_string(tb[ME_STATUS]) : "";
	if (!strcmp(st, "present_on"))
		sensord_module_event(2);
	else if (!strcmp(st, "absent"))
		sensord_module_event(0);
	else if (!strcmp(st, "present_off") || !strcmp(st, "gpio_fault"))
		sensord_module_event(1);
}

static struct ubus_event_handler module_ev;

/* ── calibration application ─────────────────────────────────── */

double calib_adjust(const struct imu_calib *c, double v, int axis,
		    int is_gyro)
{
	if (!c || !c->valid)
		return v;
	if (is_gyro)
		return v * c->gyro_scale + c->gyro_bias[axis];
	return v * c->accel_scale + c->accel_bias[axis];
}

/* ── ubus methods ────────────────────────────────────────────── */

static int sensord_list(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	/* {"sensors": [...]} — a top-level blobmsg array with an empty name
	 * serializes as invalid JSON (`{ [ ... ] }`); the named array is the
	 * documented IDL shape */
	iio_refresh();
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "sensors");

	for (int i = 0; i < MAX_IMUS; i++) {
		if (!imus[i].present) continue;   /* absent modules not listed */
		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "id", i);
		blobmsg_add_string(&b, "type", "imu");
		blobmsg_add_string(&b, "name",
				   i == 0 ? "LSM6DSVQ (body)"
					  : "LSM6DSVQ (camera-2 ext)");
		blobmsg_add_u32(&b, "odr_max", ODR_MAX_HZ);
		blobmsg_add_string(&b, "calib",
				   imus[i].calib.valid ? "applied" : "absent");
		blobmsg_close_table(&b, t);
	}

	blobmsg_close_array(&b, arr);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int read_axis(const char *base, const char *prefix, char axis)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s_%c_raw", base, prefix, axis);
	return (int)read_num(p);
}

int imu_wait_ready(int imu)
{
	const struct imu_dev *d = &imus[imu];

	/* gravity shows in at least one accel axis once the chip samples */
	for (int i = 0; i < 40; i++) {          /* 40 x 50 ms */
		if (read_axis(d->accel_path, "in_accel", 'x') ||
		    read_axis(d->accel_path, "in_accel", 'y') ||
		    read_axis(d->accel_path, "in_accel", 'z'))
			return 0;
		usleep(50 * 1000);
	}
	return -1;
}

static int sensord_read(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__READ_MAX];
	blobmsg_parse(read_policy, __READ_MAX, tb, blob_data(msg),
		      blob_len(msg));

	int id = tb[READ_ID] ? blobmsg_get_u32(tb[READ_ID]) : 0;
	iio_refresh();
	if (id < 0 || id >= MAX_IMUS || !imus[id].present)
		return UBUS_STATUS_NOT_FOUND;

	if (imu_wait_ready(id))
		return UBUS_STATUS_NO_DATA;         /* still re-initializing: 409 */

	const struct imu_dev *d = &imus[id];
	int ax = read_axis(d->accel_path, "in_accel", 'x');
	int ay = read_axis(d->accel_path, "in_accel", 'y');
	int az = read_axis(d->accel_path, "in_accel", 'z');
	int gx = read_axis(d->gyro_path, "in_anglvel", 'x');
	int gy = read_axis(d->gyro_path, "in_anglvel", 'y');
	int gz = read_axis(d->gyro_path, "in_anglvel", 'z');

	/* Temperature (shared die, read from gyro device); without a scale
	 * the value means nothing and the reply leaves it out */
	double temp = read_num_fmt("%s/in_temp_raw", d->gyro_path);
	double temp_off = read_num_fmt("%s/in_temp_offset", d->gyro_path);
	double temp_sc = read_num_fmt("%s/in_temp_scale", d->gyro_path);
	int has_temp = temp_sc != 0.0;
	if (has_temp)
		temp = round((temp + temp_off) * temp_sc);

	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	uint64_t ts_ns = (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;

	/* digits the sensor resolves: g in 0.1 mg steps, dps in 0.01 */
	const struct imu_calib *cb = &d->calib;
	blob_buf_init(&b, 0);
	blobmsg_add_double(&b, "ax", round(calib_adjust(cb, ax * d->accel_scale, 0, 0) * 10000) / 10000);
	blobmsg_add_double(&b, "ay", round(calib_adjust(cb, ay * d->accel_scale, 1, 0) * 10000) / 10000);
	blobmsg_add_double(&b, "az", round(calib_adjust(cb, az * d->accel_scale, 2, 0) * 10000) / 10000);
	blobmsg_add_double(&b, "gx", round(calib_adjust(cb, gx * d->gyro_scale, 0, 1) * 100) / 100);
	blobmsg_add_double(&b, "gy", round(calib_adjust(cb, gy * d->gyro_scale, 1, 1) * 100) / 100);
	blobmsg_add_double(&b, "gz", round(calib_adjust(cb, gz * d->gyro_scale, 2, 1) * 100) / 100);
	if (has_temp)
		blobmsg_add_double(&b, "temp", temp);
	blobmsg_add_u64(&b, "ts_ns", ts_ns);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* sensor.stream.start / sensor.stream.stop — thin wrappers; the state
 * machine lives in stream.c. */
enum { SS_ID, SS_ODR, SS_DUR, __SS_MAX };
static const struct blobmsg_policy stream_start_policy[] = {
	[SS_ID]  = { .name = "id",       .type = BLOBMSG_TYPE_INT32 },
	[SS_ODR] = { .name = "odr_hz",   .type = BLOBMSG_TYPE_INT32 },
	[SS_DUR] = { .name = "duration", .type = BLOBMSG_TYPE_INT32 },
};

static int sensord_stream_start(struct ubus_context *c, struct ubus_object *obj,
				struct ubus_request_data *req,
				const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__SS_MAX];
	blobmsg_parse(stream_start_policy, __SS_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[SS_ODR])
		return UBUS_STATUS_INVALID_ARGUMENT;

	int imu = tb[SS_ID] ? blobmsg_get_u32(tb[SS_ID]) : 0;
	int odr = blobmsg_get_u32(tb[SS_ODR]);
	int dur = tb[SS_DUR] ? blobmsg_get_u32(tb[SS_DUR]) : 0;

	blob_buf_init(&b, 0);
	int ret = stream_start(imu, odr, dur, &b);
	if (ret)
		return ret;
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { ST_SID, __ST_MAX };
static const struct blobmsg_policy stream_stop_policy[] = {
	[ST_SID] = { .name = "session_id", .type = BLOBMSG_TYPE_INT32 },
};

static int sensord_stream_stop(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__ST_MAX];
	blobmsg_parse(stream_stop_policy, __ST_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[ST_SID])
		return UBUS_STATUS_INVALID_ARGUMENT;

	uint64_t delivered = 0;
	int ret = stream_stop(blobmsg_get_u32(tb[ST_SID]), &delivered);
	if (ret)
		return ret;
	blob_buf_init(&b, 0);
	blobmsg_add_u64(&b, "samples_delivered", delivered);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* sensor.record.start / stop / status — the .rgimu file sink (stream.c):
 * the session's IMU track written by the daemon that samples it, no socket. */
enum { SR_ID, SR_ODR, SR_DIR, __SR_MAX };
static const struct blobmsg_policy record_policy[] = {
	[SR_ID]  = { .name = "id",     .type = BLOBMSG_TYPE_INT32 },
	[SR_ODR] = { .name = "odr_hz", .type = BLOBMSG_TYPE_INT32 },
	[SR_DIR] = { .name = "dir",    .type = BLOBMSG_TYPE_STRING },
};
static const struct blobmsg_policy record_stop_policy[] = {
	[SR_ID]  = { .name = "id",     .type = BLOBMSG_TYPE_INT32 },
};

static int sensord_record_start(struct ubus_context *c, struct ubus_object *obj,
				struct ubus_request_data *req,
				const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__SR_MAX];
	blobmsg_parse(record_policy, __SR_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[SR_DIR])
		return UBUS_STATUS_INVALID_ARGUMENT;

	blob_buf_init(&b, 0);
	int ret = record_start(tb[SR_ID] ? (int)blobmsg_get_u32(tb[SR_ID]) : 0,
			       tb[SR_ODR] ? (int)blobmsg_get_u32(tb[SR_ODR]) : 120,
			       blobmsg_get_string(tb[SR_DIR]), &b);
	if (ret)
		return ret;
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int sensord_record_stop(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__SR_MAX];
	blobmsg_parse(record_stop_policy, ARRAY_SIZE(record_stop_policy), tb,
		      blob_data(msg), blob_len(msg));

	blob_buf_init(&b, 0);
	int ret = record_stop(tb[SR_ID] ? (int)blobmsg_get_u32(tb[SR_ID]) : 0, &b);
	if (ret)
		return ret;
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int sensord_record_status(struct ubus_context *c, struct ubus_object *obj,
				 struct ubus_request_data *req,
				 const char *method, struct blob_attr *msg)
{
	blob_buf_init(&b, 0);
	record_status(&b);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* sensor.calib.status / apply — storage on the calib partition.
 * The admin grant is accepted-unenforced until the
 * reGogglesd session layer provides caller identity (noted in the docs). */
enum { CB_ID, __CB_MAX };
static const struct blobmsg_policy calib_status_policy[] = {
	[CB_ID] = { .name = "id", .type = BLOBMSG_TYPE_INT32 },
};

static int sensord_calib_status(struct ubus_context *c, struct ubus_object *obj,
				struct ubus_request_data *req,
				const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__CB_MAX];
	blobmsg_parse(calib_status_policy, __CB_MAX, tb, blob_data(msg),
		      blob_len(msg));
	int id = tb[CB_ID] ? blobmsg_get_u32(tb[CB_ID]) : 0;
	if (id < 0 || id >= MAX_IMUS)
		return UBUS_STATUS_NOT_FOUND;

	calib_load(id);   /* reflect stored state, not just memory */
	struct imu_calib *cb = &imus[id].calib;

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "id", id);
	blobmsg_add_string(&b, "state", cb->valid ? "applied" : "absent");
	blobmsg_add_string(&b, "rig_id", cb->valid ? cb->rig_id : "");
	blobmsg_add_string(&b, "date", cb->valid ? cb->date : "");
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { CA_ID, CA_PARAMS, __CA_MAX };
static const struct blobmsg_policy calib_apply_policy[] = {
	[CA_ID]     = { .name = "id",     .type = BLOBMSG_TYPE_INT32 },
	[CA_PARAMS] = { .name = "params", .type = BLOBMSG_TYPE_TABLE },
};

static int sensord_calib_apply(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__CA_MAX];
	blobmsg_parse(calib_apply_policy, __CA_MAX, tb, blob_data(msg),
		      blob_len(msg));
	int id = tb[CA_ID] ? blobmsg_get_u32(tb[CA_ID]) : 0;
	if (id < 0 || id >= MAX_IMUS || !imus[id].present)
		return UBUS_STATUS_NOT_FOUND;
	if (!tb[CA_PARAMS])
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (!calib_available())
		return UBUS_STATUS_NOT_SUPPORTED;   /* partition not mounted */

	struct imu_calib parsed;
	if (calib_parse_params(tb[CA_PARAMS], &parsed))
		return UBUS_STATUS_INVALID_ARGUMENT;

	imus[id].calib = parsed;
	if (calib_store(id)) {
		calib_load(id);   /* revert memory to stored state */
		return UBUS_STATUS_UNKNOWN_ERROR;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int sensord_sync_status(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	/* locked = IMU present and its IIO clock set to boottime (done at
	 * discovery and again after every slot power cycle); den / int_en are
	 * the camera-frame sync switches. */
	iio_refresh();
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "imus");
	for (int i = 0; i < MAX_IMUS; i++) {
		void *e = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "id", i);
		blobmsg_add_u8(&b, "present", imus[i].present);
		blobmsg_add_u8(&b, "locked", imus[i].present);
		if (imus[i].present) {
			int den = -1, inten = -1, odr = -1;

			rsysfs_int(imus[i].accel_path, "den_enable", &den);
			rsysfs_int(imus[i].accel_path, "int_enable", &inten);
			rsysfs_int(imus[i].accel_path, "sampling_frequency", &odr);
			if (den >= 0)
				blobmsg_add_u8(&b, "den", den);
			if (inten >= 0)
				blobmsg_add_u8(&b, "int_en", inten);
			if (odr > 0)
				blobmsg_add_u32(&b, "odr_hz", odr);
		}
		blobmsg_close_table(&b, e);
	}
	blobmsg_close_array(&b, arr);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static const struct blobmsg_policy sync_cfg_policy[] = {
	[0] = { .name = "id", .type = BLOBMSG_TYPE_INT32 },
	[1] = { .name = "den", .type = 0 },
	[2] = { .name = "int_en", .type = 0 },
};

/* sync.status reports these as bools; JS clients naturally send bools
 * back — accept int or bool, reject other types LOUDLY (a type mismatch
 * inside blobmsg_parse is a silent drop: the write never happens and
 * the caller still gets a 200) */
static int knob_val(struct blob_attr *attr)
{
	if (blobmsg_type(attr) == BLOBMSG_TYPE_INT32)
		return blobmsg_get_u32(attr) ? 1 : 0;
	if (blobmsg_type(attr) == BLOBMSG_TYPE_BOOL)
		return blobmsg_get_u8(attr) ? 1 : 0;
	return -1;
}

static int sensord_sync_config(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[3];
	int id = 0;
	char val[8];

	blobmsg_parse(sync_cfg_policy, 3, tb, blob_data(msg), blob_len(msg));
	if (tb[0])
		id = blobmsg_get_u32(tb[0]);
	if (id < 0 || id >= MAX_IMUS || !imus[id].present)
		return UBUS_STATUS_NOT_FOUND;

	/* both knobs live on the (combined) device sysfs */
	if (tb[1]) {
		int v = knob_val(tb[1]);
		if (v < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(val, sizeof(val), "%d", v);
		if (wsysfs(imus[id].accel_path, "den_enable", val))
			return UBUS_STATUS_NOT_SUPPORTED;
	}
	if (tb[2]) {
		int v = knob_val(tb[2]);
		if (v < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(val, sizeof(val), "%d", v);
		if (wsysfs(imus[id].accel_path, "int_enable", val))
			return UBUS_STATUS_NOT_SUPPORTED;
	}
	return sensord_sync_status(c, obj, req, method, msg);
}

/* ── registration ────────────────────────────────────────────── */

static const struct ubus_method sensord_methods[] = {
	UBUS_METHOD_NOARG("sensor.list", sensord_list),
	UBUS_METHOD("sensor.imu.read", sensord_read, read_policy),
	UBUS_METHOD("sensor.stream.start", sensord_stream_start,
		    stream_start_policy),
	UBUS_METHOD("sensor.stream.stop", sensord_stream_stop,
		    stream_stop_policy),
	UBUS_METHOD("sensor.record.start", sensord_record_start,
		    record_policy),
	UBUS_METHOD("sensor.record.stop", sensord_record_stop,
		    record_stop_policy),
	UBUS_METHOD_NOARG("sensor.record.status", sensord_record_status),
	UBUS_METHOD("sensor.calib.status", sensord_calib_status,
		    calib_status_policy),
	UBUS_METHOD("sensor.calib.apply", sensord_calib_apply,
		    calib_apply_policy),
	UBUS_METHOD_NOARG("sensor.sync.status", sensord_sync_status),
	UBUS_METHOD("sensor.sync.config", sensord_sync_config,
		    sync_cfg_policy),
};

static struct ubus_object_type sensord_type =
	UBUS_OBJECT_TYPE("regoggles.sensor", sensord_methods);

static struct ubus_object sensord_obj = {
	.name = "regoggles.sensor",
	.type = &sensord_type,
	.methods = sensord_methods,
	.n_methods = ARRAY_SIZE(sensord_methods),
};

static void conn_lost(struct ubus_context *c)
{
	/* same as the libubus default, but loud: a silent exit looks like a
	 * crash from the outside (cost us an hour on EVT2 once) */
	fprintf(stderr, "sensord: ubus connection LOST, exiting\n");
	uloop_end();
}

static void fatalsig(int sig)
{
	fprintf(stderr, "sensord: fatal signal %d\n", sig);
	signal(sig, SIG_DFL);
	raise(sig);
}

/* TERM/INT unwind like a clean exit: sessions are torn down and the IIO
 * buffers switched off (a killed instance would otherwise leave the
 * sensors running into their buffers). A loop that does not end within
 * 2 s is left. */
static void stopsig(int sig)
{
	static int once;

	if (once++)
		_exit(1);
	alarm(2);
	uloop_end();
}

int main(void)
{
	regoggles_version_publish("regoggles-sensord");
	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);   /* daemon standard: survive terminal hangup
				    * (also lets test harnesses launch us from
				    * exiting shells — busybox has no setsid/
				    * nohup applets on this image) */
	signal(SIGTERM, stopsig);
	signal(SIGINT, stopsig);
	signal(SIGALRM, stopsig);
	signal(SIGSEGV, fatalsig);
	signal(SIGABRT, fatalsig);
	uloop_init();

	iio_refresh();
	stream_boot_reset();
	for (int i = 0; i < MAX_IMUS; i++) {
		calib_load(i);
		if (imus[i].present)
			fprintf(stderr, "sensord: IMU%d @ %s (calib %s)\n",
				i, imus[i].i2c_addr,
				imus[i].calib.valid ? "applied" : "absent");
	}

	/* ubusd's socket may not exist yet when the S-scripts run at boot
	 * (observed on EVT2: S51-S53 race ubusd startup) — retry briefly
	 * instead of exiting. */
	int tries = 0;
	do {
		/* REGOGGLES_UBUS_SOCK: host tests point at a test ubusd */
		ctx = ubus_connect(getenv("REGOGGLES_UBUS_SOCK"));
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "sensord: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ctx->connection_lost = conn_lost;
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &sensord_obj)) {
		fprintf(stderr, "sensord: ubus_add_object failed\n"); return 1;
	}
	/* sysd publishes sys.module.N on ubusd's event bus */
	memset(&module_ev, 0, sizeof(module_ev));
	module_ev.cb = module_recv;
	if (ubus_register_event_handler(ctx, &module_ev, "sys.module.1") == 0)
		fprintf(stderr, "sensord: following extension slot 1\n");
	uloop_run();
	fprintf(stderr, "sensord: uloop ended\n");
	stream_shutdown_all();
	ubus_free(ctx);
	uloop_done();
	return 0;
}
