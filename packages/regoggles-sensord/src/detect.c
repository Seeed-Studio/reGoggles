/* detect — software detectors on merged samples (see detect.h). Axis
 * convention for orientation (glasses frame, z forward, y up when worn):
 * +x landscape, -x landscape-inv, +y portrait, -y portrait-inv; the
 * dominant-gravity axis wins with a cos(45°) dominance band. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "detect.h"
#include "sensord.h"

#define TAP_ARM_G        2.5   /* |a| above this arms the tap detector */
#define TAP_RELEASE_G    1.5   /* ... below this inside the window fires */
#define TAP_WINDOW_MS    120
#define FF_ENTER_G       0.25  /* |a| below this starts freefall */
#define FF_REARM_G       0.5   /* ... above this re-arms it */
#define FF_MIN_MS        80    /* minimum sustain before the event */
#define OR_DOMINANCE     0.707 /* cos(45°) hysteresis band */
#define OR_STABLE_MS     200
#define EVT_FLOOR_MS     100   /* per-type minimum event spacing */

static double mag3(double x, double y, double z)
{
	return sqrt(x * x + y * y + z * z);
}

static const char *classify(double ax, double ay, double az)
{
	double m = mag3(ax, ay, az);
	if (m < 1e-9)
		return NULL;
	ax /= m; ay /= m; az /= m;
	/* glasses-frame mapping, placeholder until EVT2 tuning:
	 * x-dominant -> landscape(±inv), y- or z-dominant -> portrait(±inv) */
	if (fabs(ax) >= OR_DOMINANCE)
		return ax >= 0 ? "landscape" : "landscape-inv";
	if (ay >= 0)
		return "portrait";
	return "portrait-inv";
}

static uint64_t ms_between(uint64_t a, uint64_t b)
{
	return a > b ? (a - b) / 1000000ULL : (b - a) / 1000000ULL;
}

void detect_init(struct detect_state *st, int imu)
{
	memset(st, 0, sizeof(*st));
	st->imu = imu;
}

void detect_feed(struct detect_state *st, const int16_t row[7],
		 double accel_scale, uint64_t ts_ns)
{
	/* row: gx gy gz ax ay az temp */
	double ax = row[3] * accel_scale;
	double ay = row[4] * accel_scale;
	double az = row[5] * accel_scale;
	double m = mag3(ax, ay, az);

	/* ── tap: spike then quick release ── */
	if (m > TAP_ARM_G) {
		st->tap_armed_mag = m;
		st->tap_armed_ns = ts_ns;
		double mx = fabs(ax), my = fabs(ay), mz = fabs(az);
		st->tap_axis = (mx >= my && mx >= mz) ? 'x'
			     : (my >= mz) ? 'y' : 'z';
	} else if (m < TAP_RELEASE_G && st->tap_armed_ns &&
		   ms_between(ts_ns, st->tap_armed_ns) <= TAP_WINDOW_MS &&
		   ms_between(ts_ns, st->last_tap_ns) >= EVT_FLOOR_MS) {
		st->last_tap_ns = ts_ns;
		st->tap_armed_ns = 0;
		char axes[2] = { st->tap_axis, 0 };
		blob_buf_init(&evt_b, 0);
		blobmsg_add_u32(&evt_b, "id", st->imu);
		blobmsg_add_u64(&evt_b, "ts_ns", ts_ns);
		blobmsg_add_string(&evt_b, "axes", axes);
		ubus_send_event(ctx, "sensor.imu.tap", evt_b.head);
	} else if (st->tap_armed_ns &&
		   ms_between(ts_ns, st->tap_armed_ns) > TAP_WINDOW_MS) {
		st->tap_armed_ns = 0;   /* window expired, no release */
	}

	/* ── freefall: sustained near-zero |a| ── */
	if (m < FF_ENTER_G) {
		if (!st->in_freefall) {
			st->in_freefall = 1;
			st->ff_started_ns = ts_ns;
		} else if (ms_between(ts_ns, st->ff_started_ns) >= FF_MIN_MS &&
			   ms_between(ts_ns, st->last_ff_ns) >= EVT_FLOOR_MS) {
			st->last_ff_ns = ts_ns;
			blob_buf_init(&evt_b, 0);
			blobmsg_add_u32(&evt_b, "id", st->imu);
			blobmsg_add_u64(&evt_b, "ts_ns", ts_ns);
			ubus_send_event(ctx, "sensor.imu.freefall", evt_b.head);
		}
	} else if (m > FF_REARM_G) {
		st->in_freefall = 0;
		st->ff_started_ns = 0;
	}

	/* ── orientation: dominant gravity axis, stable 200 ms ── */
	const char *o = classify(ax, ay, az);
	if (o) {
		if (!st->orient_cand[0] || strcmp(st->orient_cand, o)) {
			snprintf(st->orient_cand, sizeof(st->orient_cand),
				 "%s", o);
			st->orient_cand_ns = ts_ns;
		} else if (!st->orient[0] ||
			   strcmp(st->orient, st->orient_cand)) {
			if (ms_between(ts_ns, st->orient_cand_ns) >=
			    OR_STABLE_MS &&
			    ms_between(ts_ns, st->last_or_ns) >= EVT_FLOOR_MS) {
				snprintf(st->orient, sizeof(st->orient), "%s",
					 st->orient_cand);
				st->last_or_ns = ts_ns;
				blob_buf_init(&evt_b, 0);
				blobmsg_add_u32(&evt_b, "id", st->imu);
				blobmsg_add_u64(&evt_b, "ts_ns", ts_ns);
				blobmsg_add_string(&evt_b, "orientation",
						   st->orient);
				ubus_send_event(ctx, "sensor.imu.orientation",
						evt_b.head);
			}
		}
	}
}
