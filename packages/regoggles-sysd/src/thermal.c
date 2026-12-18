/* thermal — the over-temperature policy: what the device stops doing as
 * it warms up.
 *
 * Five levels on the cpu zone's temperature:
 *   0 ok          nothing is limited
 *   1 limited     video bitrate capped, Wi-Fi TX power lowered, downloads
 *                 from non-USB clients paced (camerad and the gateway
 *                 apply it; they only look at the level and the limits)
 *   2 no_stream   streams stop and may not start; a recording carries on
 *                 without its preview
 *   3 no_capture  capture sessions end and may not start
 *   4 shutdown    T3 + 5: both indicators flash fast for 3 s, then the
 *                 board powers off like sys.poweroff does (reason
 *                 thermal); cooling below the threshold inside those 3 s
 *                 cancels it. The reading is kept in
 *                 /etc/regoggles/thermal-shutdown for the next boot.
 * A level is entered once the reading has held past its threshold for
 * enter_s (it may jump several levels at once) and left one level at a
 * time after the reading has stayed below threshold − hysteresis for
 * exit_s. sys.thermal fires on every level change and whenever the limits
 * in effect change; every change is also appended to
 * /mnt/UDISK/regoggles-thermal.log. The kernel clamps the CPUs from
 * THERMAL_KERNEL_THROTTLE_C whatever the thresholds (see
 * thermal_sync_kernel); levels 1-3 compare the reading averaged over
 * avg_s seconds, so a plateau that only touches a threshold does not
 * trip, while level 4 looks at the reading itself.
 * Thresholds and limits come from
 * /etc/regoggles/thermal.conf
 * ("key value" per line) while that file exists. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include "sysd.h"

#define THERMAL_CONF (getenv("SYSD_THERMAL_CONF") ? getenv("SYSD_THERMAL_CONF") : \
		      "/etc/regoggles/thermal.conf")
#define THERMAL_LOG "/mnt/UDISK/regoggles-thermal.log"
#define THERMAL_LOG_MAX (64 * 1024)
#define THERMAL_POLL_MS 1000
#define THERMAL_HISTORY 16
#define THERMAL_T3_MAX 79        /* level 4 (T3 + margin) must come before the 85 °C power-off */
#define THERMAL_KERNEL_THROTTLE_C 70  /* the kernel clamps the CPUs from here, whatever the thresholds:
				       * the plateau the approved streaming configurations settle at */
#define THERMAL_AVG_DEF 30       /* levels 1-3 compare the reading averaged over this many seconds */
#define THERMAL_AVG_MAX 120
#define THERMAL_SHUTDOWN_MARGIN 5 /* level 4 at T3 + this */
#define THERMAL_SHUTDOWN_MS 3000  /* the indication before the board goes off */
#define THERMAL_SHUTDOWN_FILE "/etc/regoggles/thermal-shutdown"
#define THERMAL_KERNEL_CRITICAL_C 85 /* the device tree's power-off, written back if an older
				      * sysd left its T3 + 15 there */
#define KERNEL_RETRY_TICKS 30    /* a trip that would not write is tried again */

enum { C_T1, C_T2, C_T3, C_HYST, C_ENTER, C_EXIT, C_BITRATE, C_TXPOWER,
       C_DOWN, C_ENABLED, C_AVG, C_KEYS };
static const char *const conf_keys[C_KEYS] = {
	"t1", "t2", "t3", "hysteresis", "enter_s", "exit_s",
	"bitrate", "txpower_dbm", "down_bytes_per_s", "enabled", "avg_s",
};
static const int conf_def[C_KEYS] = { 65, 70, 75, 5, 5, 30, 2000000, 0, 1000000, 1,
				      THERMAL_AVG_DEF };
static int conf[C_KEYS];

static const char *const level_name[] = { "ok", "limited", "no_stream", "no_capture",
					   "shutdown" };
#define THERMAL_MAX_LEVEL 4

static int last_shutdown_c;        /* the previous boot ended at this reading */
static long long last_shutdown_ms; /* wall clock of that shutdown, 0 = unset */

static int shutdown_c(void)
{
	return conf[C_T3] + THERMAL_SHUTDOWN_MARGIN;
}
static const char *const zone_name[] = { "cpu", "ve", "npu" };

static int level;
static int pend, pend_n;         /* the level being counted towards */
static long since;               /* uptime (s) when the current level was entered */
static int temp_c = -1;          /* the policy's reading: the cpu zone */
static int zone_c[3];            /* cpu, ve, npu — diagnostics only */
static int zone_found[3];

static struct uloop_timeout thermal_timer;
static struct blob_buf tb;

struct thist {
	long long epoch_ms;      /* 0 = the clock was never set */
	long boot_s;
	int level, prev, temp_c;
};
static struct thist hist[THERMAL_HISTORY];
static int hist_n;

/* the kernel wall as last written / read back */
static int k_throttle, k_critical, k_synced;
static unsigned char avg_ring[THERMAL_AVG_MAX];   /* the last readings, for the average */
static int avg_n, avg_i, avg_sum, avg_win, temp_avg = -1;

static long long wall_ms(void)
{
	struct timeval tv;

	if (!sysd_clock_valid() || gettimeofday(&tv, NULL))
		return 0;
	return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* one line on UDISK per event (a write there costs the uloop 100-450 ms,
 * so never per poll); the file starts over past THERMAL_LOG_MAX */
void thermal_logf(const char *fmt, ...)
{
	char msg[256], line[320];
	va_list ap;
	struct stat st;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (getenv("SYSD_SETTIME_DISABLE"))
		return;                 /* host tests have no UDISK */
	snprintf(line, sizeof(line), "%lld %ld %s\n", wall_ms(), sysd_uptime_s(), msg);
	if (stat(THERMAL_LOG, &st) == 0 && st.st_size > THERMAL_LOG_MAX)
		truncate(THERMAL_LOG, 0);
	FILE *f = fopen(THERMAL_LOG, "a");
	if (!f)
		return;
	fputs(line, f);
	fclose(f);
}

static int conf_equal(const int *a, const int *b)
{
	return !memcmp(a, b, C_KEYS * sizeof(int));
}

static int conf_valid(const int *c)
{
	return c[C_T1] >= 30 && c[C_T1] < c[C_T2] && c[C_T2] < c[C_T3] &&
	       c[C_T3] <= THERMAL_T3_MAX && c[C_HYST] >= 1 && c[C_HYST] <= 15 &&
	       c[C_ENTER] >= 1 && c[C_ENTER] <= 120 &&
	       c[C_EXIT] >= 1 && c[C_EXIT] <= 3600 &&
	       c[C_BITRATE] >= 200000 && c[C_BITRATE] <= 12000000 &&
	       c[C_TXPOWER] >= 0 && c[C_TXPOWER] <= 20 &&
	       c[C_DOWN] >= 0 && c[C_DOWN] <= 200000000 &&
	       (c[C_ENABLED] == 0 || c[C_ENABLED] == 1) &&
	       c[C_AVG] >= 5 && c[C_AVG] <= THERMAL_AVG_MAX;
}

static int conf_parse(int *c)
{
	char key[32];
	int val;

	memcpy(c, conf_def, sizeof(conf_def));
	FILE *f = fopen(THERMAL_CONF, "r");
	if (!f)
		return 1;
	while (fscanf(f, "%31s %d", key, &val) == 2)
		for (int i = 0; i < C_KEYS; i++)
			if (!strcmp(key, conf_keys[i]))
				c[i] = val;
	fclose(f);
	return conf_valid(c);
}

static void add_limits(struct blob_buf *b)
{
	int on = level >= 1;
	void *t = blobmsg_open_table(b, "limits");

	/* 0 = not limited */
	blobmsg_add_u32(b, "bitrate", on ? conf[C_BITRATE] : 0);
	blobmsg_add_u32(b, "txpower_dbm", on ? conf[C_TXPOWER] : 0);
	blobmsg_add_u32(b, "down_bytes_per_s", on ? conf[C_DOWN] : 0);
	blobmsg_close_table(b, t);
}

static void thermal_event(int prev)
{
	blob_buf_init(&evt_b, 0);
	blobmsg_add_u8(&evt_b, "enabled", conf[C_ENABLED] != 0);
	blobmsg_add_u32(&evt_b, "level", level);
	blobmsg_add_u32(&evt_b, "prev", prev);
	blobmsg_add_string(&evt_b, "name", level_name[level]);
	blobmsg_add_u32(&evt_b, "temp_c", temp_c < 0 ? 0 : temp_c);
	blobmsg_add_u32(&evt_b, "temp_avg", temp_avg < 0 ? 0 : temp_avg);
	add_limits(&evt_b);
	ubus_send_event(ctx, "sys.thermal", evt_b.head);
}

static void zones_log(char *out, size_t len)
{
	snprintf(out, len, "zones cpu=%d ve=%d npu=%d", temp_c,
		 zone_found[1] ? zone_c[1] : -1, zone_found[2] ? zone_c[2] : -1);
}

static void thermal_set_level(int new)
{
	char z[64];
	int prev = level;

	if (new == THERMAL_MAX_LEVEL && prev < THERMAL_MAX_LEVEL) {
		sysd_poweroff_schedule("thermal", THERMAL_SHUTDOWN_MS, temp_c);
		thermal_logf("shutdown in %d ms unless it cools below %d C",
			     THERMAL_SHUTDOWN_MS, shutdown_c());
	} else if (prev == THERMAL_MAX_LEVEL && new < THERMAL_MAX_LEVEL) {
		sysd_poweroff_cancel();
		thermal_logf("shutdown cancelled at %d C", temp_c);
	}
	level = new;
	pend_n = 0;
	since = sysd_uptime_s();
	if (hist_n < THERMAL_HISTORY)
		hist_n++;
	memmove(hist + 1, hist, (hist_n - 1) * sizeof(hist[0]));
	hist[0].epoch_ms = wall_ms();
	hist[0].boot_s = since;
	hist[0].level = level;
	hist[0].prev = prev;
	hist[0].temp_c = temp_c;
	zones_log(z, sizeof(z));
	fprintf(stderr, "sysd: thermal: %s -> %s (%d C, %s)\n",
		level_name[prev], level_name[level], temp_c, z);
	thermal_logf("level %d (%s) prev %d (%s) temp %d %s", level,
		     level_name[level], prev, level_name[prev], temp_c, z);
	if (new == THERMAL_MAX_LEVEL)
		fprintf(stderr, "sysd: thermal: SHUTDOWN at %d C in %d ms\n",
			temp_c, THERMAL_SHUTDOWN_MS);
	wifi_tx_power_limit(level >= 1 ? conf[C_TXPOWER] : 0);
	led_set_thermal(level);
	thermal_event(prev);
}

/* ── the kernel's own trips ───────────────────────────────────────── */

static int zone_index(const char *needle)
{
	char p[128], t[64];

	for (int i = 0; i < 8; i++) {
		snprintf(p, sizeof(p), "/sys/class/thermal/thermal_zone%d/type", i);
		sysd_read_line(p, t, sizeof(t), "");
		if (t[0] && strstr(t, needle))
			return i;
	}
	return -1;
}

static int trip_read(int z, int trip)
{
	char p[160], t[32];

	snprintf(p, sizeof(p),
		 "/sys/class/thermal/thermal_zone%d/trip_point_%d_temp", z, trip);
	sysd_read_line(p, t, sizeof(t), "");
	return t[0] ? atoi(t) : -1;
}

static void trip_write(int z, int trip, int c)
{
	char p[160];
	FILE *f;

	snprintf(p, sizeof(p),
		 "/sys/class/thermal/thermal_zone%d/trip_point_%d_temp", z, trip);
	f = fopen(p, "w");
	if (!f)
		return;
	fprintf(f, "%d\n", c * 1000);
	fclose(f);
}

static int kernel_critical(void)
{
	return THERMAL_KERNEL_CRITICAL_C;
}

/* The kernel's only cooling device here is the CPU frequency (the video
 * engine, NPU and ISP have none), and the CPU is not what heats the board
 * — but the clamp is what makes the plateau: both cameras at 720p or one
 * at 2K over Wi-Fi settle at about 70 °C with the CPUs clamped from
 * there (shell about 38 °C). So the clamp point is fixed at
 * THERMAL_KERNEL_THROTTLE_C whatever the thresholds, and the policy acts
 * only when the clamp is not enough (the average over the plateau).
 * The zones run the kernel's power_allocator: their first passive trip is
 * its switch-on point, the second (the one the CPUs are mapped to) its
 * set point.
 *   trips 0 and 1 = 70         hold 70 by budgeting CPU power
 *   trip 2         = 85         power off (the device tree's, written back)
 * Written only when a value differs, read back to be sure. */
static void thermal_sync_kernel(void)
{
	int throttle = THERMAL_KERNEL_THROTTLE_C, crit = kernel_critical();
	int want[3] = { throttle, throttle, crit };
	int ok = 1, wrote = 0;

	if (getenv("SYSD_THERMAL_SYSFS_DISABLE"))
		return;                 /* host tests: no thermal sysfs */
	if (k_synced && crit == k_critical)
		return;
	for (int i = 0; i < 3; i++) {
		int z = zone_index(zone_name[i]);

		if (z < 0)
			continue;
		for (int trip = 0; trip < 3; trip++) {
			if (trip_read(z, trip) != want[trip] * 1000) {
				trip_write(z, trip, want[trip]);
				wrote = 1;
			}
			if (trip_read(z, trip) != want[trip] * 1000)
				ok = 0;
		}
	}
	k_throttle = throttle;
	k_critical = crit;
	k_synced = ok;
	thermal_logf("kernel wall: throttle from %d, critical %d (%s)", throttle, crit,
		     ok ? (wrote ? "written" : "already set") : "NOT applied");
	fprintf(stderr, "sysd: thermal: kernel wall throttle from %d critical %d (%s)\n",
		throttle, crit, ok ? (wrote ? "written" : "already set") : "NOT applied");
}

/* what the level and the limits mean for the rest of the system */
static void thermal_apply(int limits_changed, int enabled_changed)
{
	thermal_sync_kernel();
	if (!conf[C_ENABLED] && level > 0) {
		thermal_set_level(0);
		return;
	}
	wifi_tx_power_limit(level >= 1 ? conf[C_TXPOWER] : 0);
	if (enabled_changed || (limits_changed && level >= 1)) {
		thermal_logf("limits at level %d: enabled %d bitrate %d txpower_dbm %d down_bytes_per_s %d",
			     level, conf[C_ENABLED], conf[C_BITRATE], conf[C_TXPOWER], conf[C_DOWN]);
		thermal_event(level);
	}
}

static void thermal_load_conf(void)
{
	int c[C_KEYS];

	if (!conf_parse(c)) {
		fprintf(stderr, "sysd: thermal: %s is invalid, defaults kept\n",
			THERMAL_CONF);
		return;
	}
	if (conf_equal(c, conf))
		return;
	int e_moved = c[C_ENABLED] != conf[C_ENABLED];
	int t_moved = c[C_T3] != conf[C_T3];
	int l_moved = c[C_BITRATE] != conf[C_BITRATE] ||
		      c[C_TXPOWER] != conf[C_TXPOWER] || c[C_DOWN] != conf[C_DOWN];
	memcpy(conf, c, sizeof(conf));
	thermal_logf("config: enabled %d t %d/%d/%d hysteresis %d enter %ds exit %ds avg %ds "
		     "bitrate %d txpower_dbm %d down_bytes_per_s %d",
		     conf[C_ENABLED], conf[C_T1], conf[C_T2], conf[C_T3], conf[C_HYST],
		     conf[C_ENTER], conf[C_EXIT], conf[C_AVG], conf[C_BITRATE], conf[C_TXPOWER],
		     conf[C_DOWN]);
	thermal_apply(l_moved || t_moved, e_moved);
}

static void read_zones(void)
{
	int found;

	for (int i = 0; i < 3; i++) {
		zone_c[i] = sysd_zone_temp_ex(zone_name[i], &found);
		zone_found[i] = found;
	}
	temp_c = zone_found[0] ? zone_c[0] : -1;
}

static void avg_push(int t)
{
	if (t < 0)
		return;
	if (conf[C_AVG] != avg_win) {         /* the window moved: start over */
		avg_win = conf[C_AVG];
		avg_n = avg_i = avg_sum = 0;
	}
	if (avg_n < avg_win) {
		avg_n++;
	} else {
		avg_sum -= avg_ring[avg_i];
	}
	avg_ring[avg_i] = t > 255 ? 255 : t;
	avg_sum += avg_ring[avg_i];
	avg_i = (avg_i + 1) % avg_win;
	temp_avg = (avg_sum + avg_n / 2) / avg_n;
}

static void thermal_tick(struct uloop_timeout *t)
{
	static int ticks;

	uloop_timeout_set(t, THERMAL_POLL_MS);
	ticks++;
	thermal_load_conf();
	read_zones();
	if (temp_c < 0)
		return;                 /* no reading: the level stays as it is */
	avg_push(temp_c);
	if (!k_synced && ticks % KERNEL_RETRY_TICKS == 0)
		thermal_sync_kernel();
	if (!conf[C_ENABLED]) {
		if (level > 0)
			thermal_set_level(0);
		pend_n = 0;
		return;
	}

	int rise = 0;
	for (int i = 0; i < 3; i++)
		if (temp_avg >= conf[C_T1 + i])
			rise = i + 1;
	if (temp_c >= shutdown_c())
		rise = THERMAL_MAX_LEVEL;
	int want = level;
	if (rise > level)
		want = rise;
	else if (level == THERMAL_MAX_LEVEL)
		want = temp_c < shutdown_c() - conf[C_HYST] ? level - 1 : level;
	else if (level > 0 && temp_avg < conf[C_T1 + level - 1] - conf[C_HYST])
		want = level - 1;
	if (want == level) {
		pend_n = 0;
		return;
	}
	if (level == THERMAL_MAX_LEVEL) {
		thermal_set_level(want);   /* cooling cancels at once */
		return;
	}
	if (want != pend) {
		pend = want;
		pend_n = 1;
	} else {
		pend_n++;
	}
	if (pend_n >= (want > level ? conf[C_ENTER] : conf[C_EXIT]))
		thermal_set_level(want);
}

int thermal_level(void)
{
	return level;
}

int thermal_c(int lvl)
{
	if (lvl == THERMAL_MAX_LEVEL)
		return shutdown_c();
	return lvl >= 1 && lvl <= 3 ? conf[C_T1 + lvl - 1] : 0;
}

int sysd_thermal(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg)
{
	long now = sysd_uptime_s();

	blob_buf_init(&tb, 0);
	blobmsg_add_u8(&tb, "enabled", conf[C_ENABLED] != 0);
	blobmsg_add_u32(&tb, "level", level);
	blobmsg_add_string(&tb, "name", level_name[level]);
	blobmsg_add_u32(&tb, "temp_c", temp_c < 0 ? 0 : temp_c);
	blobmsg_add_u32(&tb, "temp_avg", temp_avg < 0 ? 0 : temp_avg);
	void *z = blobmsg_open_table(&tb, "zones");
	for (int i = 0; i < 3; i++)
		if (zone_found[i])
			blobmsg_add_u32(&tb, zone_name[i], zone_c[i]);
	blobmsg_close_table(&tb, z);
	blobmsg_add_u32(&tb, "since_s", level ? (uint32_t)(now - since) : 0);
	void *th = blobmsg_open_table(&tb, "thresholds");
	blobmsg_add_u32(&tb, "t1", conf[C_T1]);
	blobmsg_add_u32(&tb, "t2", conf[C_T2]);
	blobmsg_add_u32(&tb, "t3", conf[C_T3]);
	blobmsg_add_u32(&tb, "hysteresis", conf[C_HYST]);
	blobmsg_add_u32(&tb, "enter_s", conf[C_ENTER]);
	blobmsg_add_u32(&tb, "exit_s", conf[C_EXIT]);
	blobmsg_add_u32(&tb, "shutdown_c", shutdown_c());
	blobmsg_add_u32(&tb, "avg_s", conf[C_AVG]);
	blobmsg_close_table(&tb, th);
	blobmsg_add_u32(&tb, "last_shutdown_c", last_shutdown_c);
	blobmsg_add_u64(&tb, "last_shutdown_epoch_ms", last_shutdown_ms);
	/* what level 1 will apply, whatever the level is now (limits are what
	 * is in effect) */
	void *pc = blobmsg_open_table(&tb, "policy");
	blobmsg_add_u32(&tb, "bitrate", conf[C_BITRATE]);
	blobmsg_add_u32(&tb, "txpower_dbm", conf[C_TXPOWER]);
	blobmsg_add_u32(&tb, "down_bytes_per_s", conf[C_DOWN]);
	blobmsg_close_table(&tb, pc);
	add_limits(&tb);
	void *k = blobmsg_open_table(&tb, "kernel");
	blobmsg_add_u32(&tb, "throttle_c", k_throttle ? k_throttle : THERMAL_KERNEL_THROTTLE_C);
	blobmsg_add_u32(&tb, "critical_c", k_critical ? k_critical : kernel_critical());
	blobmsg_add_u8(&tb, "synced", k_synced);
	blobmsg_close_table(&tb, k);
	void *h = blobmsg_open_array(&tb, "history");
	for (int i = hist_n - 1; i >= 0; i--) {
		void *e = blobmsg_open_table(&tb, NULL);
		blobmsg_add_u64(&tb, "epoch_ms", hist[i].epoch_ms);
		blobmsg_add_u32(&tb, "boot_s", hist[i].boot_s);
		blobmsg_add_u32(&tb, "level", hist[i].level);
		blobmsg_add_u32(&tb, "prev", hist[i].prev);
		blobmsg_add_u32(&tb, "temp_c", hist[i].temp_c);
		blobmsg_close_table(&tb, e);
	}
	blobmsg_close_table(&tb, h);
	return ubus_send_reply(c, req, tb.head);
}

enum { TS_T1, TS_T2, TS_T3, TS_HYST, TS_ENTER, TS_EXIT, TS_BITRATE,
       TS_TXPOWER, TS_DOWN, TS_ENABLED, TS_AVG, __TS_MAX };
_Static_assert(__TS_MAX == THERMAL_SET_ARGS, "thermal set policy size");
const struct blobmsg_policy thermal_set_policy[THERMAL_SET_ARGS] = {
	[TS_T1]      = { .name = "t1", .type = BLOBMSG_TYPE_INT32 },
	[TS_T2]      = { .name = "t2", .type = BLOBMSG_TYPE_INT32 },
	[TS_T3]      = { .name = "t3", .type = BLOBMSG_TYPE_INT32 },
	[TS_HYST]    = { .name = "hysteresis", .type = BLOBMSG_TYPE_INT32 },
	[TS_ENTER]   = { .name = "enter_s", .type = BLOBMSG_TYPE_INT32 },
	[TS_EXIT]    = { .name = "exit_s", .type = BLOBMSG_TYPE_INT32 },
	[TS_BITRATE] = { .name = "bitrate", .type = BLOBMSG_TYPE_INT32 },
	[TS_TXPOWER] = { .name = "txpower_dbm", .type = BLOBMSG_TYPE_INT32 },
	[TS_DOWN]    = { .name = "down_bytes_per_s", .type = BLOBMSG_TYPE_INT32 },
	[TS_ENABLED] = { .name = "enabled", .type = BLOBMSG_TYPE_BOOL },
	[TS_AVG]     = { .name = "avg_s", .type = BLOBMSG_TYPE_INT32 },
};

/* sys.thermal.set: every argument is optional; the file always comes out
 * complete, so it is the whole configuration and nothing is inherited */
int sysd_thermal_set(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	struct blob_attr *tb[__TS_MAX];
	int n[C_KEYS];
	char tmp[160];
	blobmsg_parse(thermal_set_policy, __TS_MAX, tb, blob_data(msg),
		      blob_len(msg));
	memcpy(n, conf, sizeof(n));
	const int slot[__TS_MAX] = { C_T1, C_T2, C_T3, C_HYST, C_ENTER, C_EXIT,
				     C_BITRATE, C_TXPOWER, C_DOWN, C_ENABLED, C_AVG };
	for (int i = 0; i < __TS_MAX; i++)
		if (tb[i])
			n[slot[i]] = (i == TS_ENABLED) ?
				(blobmsg_get_bool(tb[i]) ? 1 : 0) :
				(int)blobmsg_get_u32(tb[i]);
	if (!conf_valid(n))
		return UBUS_STATUS_INVALID_ARGUMENT;

	snprintf(tmp, sizeof(tmp), "%s.tmp", THERMAL_CONF);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return UBUS_STATUS_UNKNOWN_ERROR;
	for (int i = 0; i < C_KEYS; i++)
		fprintf(f, "%s %d\n", conf_keys[i], n[i]);
	fclose(f);
	if (rename(tmp, THERMAL_CONF)) {
		unlink(tmp);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	int e_moved = n[C_ENABLED] != conf[C_ENABLED];
	int t_moved = n[C_T3] != conf[C_T3];
	int l_moved = n[C_BITRATE] != conf[C_BITRATE] ||
		      n[C_TXPOWER] != conf[C_TXPOWER] || n[C_DOWN] != conf[C_DOWN];
	memcpy(conf, n, sizeof(conf));
	thermal_logf("config set: enabled %d t %d/%d/%d hysteresis %d enter %ds exit %ds avg %ds "
		     "bitrate %d txpower_dbm %d down_bytes_per_s %d",
		     conf[C_ENABLED], conf[C_T1], conf[C_T2], conf[C_T3], conf[C_HYST],
		     conf[C_ENTER], conf[C_EXIT], conf[C_AVG], conf[C_BITRATE], conf[C_TXPOWER],
		     conf[C_DOWN]);
	pend_n = 0;                /* the thresholds moved: count afresh */
	thermal_apply(l_moved || t_moved, e_moved);
	return sysd_thermal(c, obj, req, method, msg);
}

/* the previous boot's over-temperature shutdown, if it ended that way:
 * "<temp> <epoch_ms>" — written by the shutdown itself */
static void last_shutdown_load(void)
{
	FILE *f = fopen(THERMAL_SHUTDOWN_FILE, "r");

	if (!f)
		return;
	if (fscanf(f, "%d %lld", &last_shutdown_c, &last_shutdown_ms) != 2)
		last_shutdown_c = 0;
	fclose(f);
}

void thermal_shutdown_record(int temp)
{
	FILE *f = fopen(THERMAL_SHUTDOWN_FILE, "w");

	if (!f)
		return;
	fprintf(f, "%d %lld\n", temp, wall_ms());
	fclose(f);
}

void thermal_init(void)
{
	int c[C_KEYS];

	memcpy(conf, conf_def, sizeof(conf_def));
	if (conf_parse(c))
		memcpy(conf, c, sizeof(conf));
	last_shutdown_load();
	if (last_shutdown_c)
		thermal_logf("previous boot ended by the thermal shutdown at %d C",
			     last_shutdown_c);
	read_zones();
	thermal_sync_kernel();
	thermal_logf("start: enabled %d level %d temp %d thresholds %d/%d/%d",
		     conf[C_ENABLED], level, temp_c, conf[C_T1], conf[C_T2], conf[C_T3]);
	thermal_apply(0, 0);
	thermal_timer.cb = thermal_tick;
	uloop_timeout_set(&thermal_timer, THERMAL_POLL_MS);
}
