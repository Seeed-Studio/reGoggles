/* calib — see calib.h. The JSON here is a fixed-key line, written by
 * calib_store and parsed back by calib_load; changing keys is a
 * coordinated change with the calibration tooling and the docs. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "calib.h"


/* SENSORD_CALIB_DIR: host integration tests point at a tmpfs. */
static const char *calib_dir(void)
{
	const char *d = getenv("SENSORD_CALIB_DIR");
	return d ? d : "/calib";
}

int calib_available(void)
{
	if (access(calib_dir(), W_OK) != 0)
		return 0;
	/* Board guard: the default /calib must be a REAL mount. The rootfs
	 * overlay makes a bare directory writable too, and calibration
	 * written there is volatile — silently losing per-board data is
	 * exactly what the calib partition exists to prevent. Test-mode
	 * (env override) skips the mount check. */
	if (getenv("SENSORD_CALIB_DIR"))
		return 1;
	FILE *f = fopen("/proc/mounts", "r");
	if (!f)
		return 0;
	char line[512], want[96];
	snprintf(want, sizeof(want), " %s ", calib_dir());
	int mounted = 0;
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, want)) {
			mounted = 1;
			break;
		}
	}
	fclose(f);
	return mounted;
}

const char *calib_path(int imu)
{
	static char p[64];
	snprintf(p, sizeof(p), "%s/imu%d.json", calib_dir(), imu);
	return p;
}

void calib_load(int imu)
{
	struct imu_calib *c = &imus[imu].calib;
	memset(c, 0, sizeof(*c));
	c->accel_scale = 1.0;
	c->gyro_scale = 1.0;

	FILE *f = fopen(calib_path(imu), "r");
	if (!f)
		return;

	char buf[512];
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return;
	}
	fclose(f);

	/* hand parser for the fixed-key line */
	const char *p;
	if ((p = strstr(buf, "\"accel_bias\":[")))
		sscanf(p + 14, "%lf,%lf,%lf", &c->accel_bias[0],
		       &c->accel_bias[1], &c->accel_bias[2]);
	if ((p = strstr(buf, "\"gyro_bias\":[")))
		sscanf(p + 13, "%lf,%lf,%lf", &c->gyro_bias[0],
		       &c->gyro_bias[1], &c->gyro_bias[2]);
	if ((p = strstr(buf, "\"accel_scale\":")))
		sscanf(p + 14, "%lf", &c->accel_scale);
	if ((p = strstr(buf, "\"gyro_scale\":")))
		sscanf(p + 13, "%lf", &c->gyro_scale);
	if ((p = strstr(buf, "\"rig_id\":\""))) {
		char *e = strchr(p + 10, '"');
		size_t n = e ? (size_t)(e - (p + 10)) : 0;
		if (n >= sizeof(c->rig_id)) n = sizeof(c->rig_id) - 1;
		memcpy(c->rig_id, p + 10, n);
		c->rig_id[n] = '\0';
	}
	if ((p = strstr(buf, "\"date\":\""))) {
		char *e = strchr(p + 8, '"');
		size_t n = e ? (size_t)(e - (p + 8)) : 0;
		if (n >= sizeof(c->date)) n = sizeof(c->date) - 1;
		memcpy(c->date, p + 8, n);
		c->date[n] = '\0';
	}
	if (c->accel_scale == 0.0) c->accel_scale = 1.0;
	if (c->gyro_scale == 0.0) c->gyro_scale = 1.0;
	c->valid = 1;
}

int calib_store(int imu)
{
	const struct imu_calib *c = &imus[imu].calib;
	const char *path = calib_path(imu);
	char tmp[80];

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return -1;
	fprintf(f,
		"{\"accel_bias\":[%.8g,%.8g,%.8g],\"accel_scale\":%.8g,"
		"\"gyro_bias\":[%.8g,%.8g,%.8g],\"gyro_scale\":%.8g,"
		"\"rig_id\":\"%s\",\"date\":\"%s\"}\n",
		c->accel_bias[0], c->accel_bias[1], c->accel_bias[2],
		c->accel_scale,
		c->gyro_bias[0], c->gyro_bias[1], c->gyro_bias[2],
		c->gyro_scale, c->rig_id, c->date);
	fclose(f);
	if (rename(tmp, path)) {
		unlink(tmp);
		return -1;
	}
	sync();
	return 0;
}

int calib_parse_params(struct blob_attr *params, struct imu_calib *out)
{
	struct blob_attr *cur;
	int rem;
	int seen = 0;

	memset(out, 0, sizeof(*out));
	out->accel_scale = 1.0;
	out->gyro_scale = 1.0;

	blobmsg_for_each_attr(cur, params, rem) {
		const char *name = blobmsg_name(cur);
		if (!name)
			continue;
		if (!strcmp(name, "accel_bias") &&
		    blobmsg_type(cur) == BLOBMSG_TYPE_ARRAY) {
			int i = 0;
			struct blob_attr *a;
			int arem;
			blobmsg_for_each_attr(a, cur, arem) {
				if (i < 3)
					out->accel_bias[i++] =
						blobmsg_get_double(a);
			}
			seen++;
		} else if (!strcmp(name, "gyro_bias") &&
			   blobmsg_type(cur) == BLOBMSG_TYPE_ARRAY) {
			int i = 0;
			struct blob_attr *a;
			int arem;
			blobmsg_for_each_attr(a, cur, arem) {
				if (i < 3)
					out->gyro_bias[i++] =
						blobmsg_get_double(a);
			}
			seen++;
		} else if (!strcmp(name, "accel_scale")) {
			out->accel_scale = blobmsg_get_double(cur);
			if (out->accel_scale == 0.0) out->accel_scale = 1.0;
			seen++;
		} else if (!strcmp(name, "gyro_scale")) {
			out->gyro_scale = blobmsg_get_double(cur);
			if (out->gyro_scale == 0.0) out->gyro_scale = 1.0;
			seen++;
		} else if (!strcmp(name, "rig_id")) {
			snprintf(out->rig_id, sizeof(out->rig_id), "%s",
				 blobmsg_get_string(cur));
			seen++;
		} else if (!strcmp(name, "date")) {
			snprintf(out->date, sizeof(out->date), "%s",
				 blobmsg_get_string(cur));
			seen++;
		}
	}
	if (!seen)
		return -1;
	out->valid = 1;
	return 0;
}
