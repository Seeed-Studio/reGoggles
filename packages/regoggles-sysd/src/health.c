/* health — the one place that decides whether the device is fine.
 *
 * Three items, three levels (ok / warn / crit): cpu_temp (°C), cpu (load
 * %, an exponential moving average over ~20 s) and mem (MemAvailable MB,
 * lower is worse). A level is entered only after the raw value has held
 * past its threshold for ENTER polls and left only after it has stayed
 * back — threshold minus a hysteresis — for EXIT polls: a recording
 * start pushes the memory down and the CPU up for a moment and must not
 * raise a warning. Events fire on level change only. The temperature is
 * not judged here: its level is the thermal policy's (thermal.c — warn
 * from the limited level, crit once capture is off), so one machine
 * decides and the two never disagree. Thresholds for cpu and mem come
 * from /etc/regoggles/health.conf ("item warn crit" per line) while that
 * file exists, so they can be tuned on the bench without a rebuild. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include "sysd.h"

#define HEALTH_CONF (getenv("SYSD_HEALTH_CONF") ? getenv("SYSD_HEALTH_CONF") : "/etc/regoggles/health.conf")
#define HEALTH_POLL_MS 3000
#define HEALTH_ENTER 2      /* polls past the threshold before entering */
#define HEALTH_EXIT 3       /* polls back in range before clearing */
#define CPU_EMA_PCT 15      /* weight of the newest sample, per cent */

enum { H_TEMP, H_CPU, H_MEM, H_ITEMS };
enum { L_OK = 0, L_WARN = 1, L_CRIT = 2 };
static const char *const level_name[] = { "ok", "warn", "crit" };

struct hitem {
	const char *name;
	const char *unit;
	int warn, crit;      /* lower is worse for mem: warn is the HIGHER number */
	int lower_worse;
	int hyst;
	int wdef, cdef;
	int value;           /* last reading, in unit; -1 = none yet */
	int level;
	int pend;            /* raw level the reading has been showing */
	int pend_n;
	long since;          /* uptime (s) when the current level was entered */
};

static struct hitem items[H_ITEMS] = {
	{ "cpu_temp", "C",  65, 75, 0, 3, 65, 75, -1, L_OK, L_OK, 0, 0 },
	{ "cpu",      "%",  85, 95, 0, 5, 85, 95, -1, L_OK, L_OK, 0, 0 },
	{ "mem",      "MB", 12,  6, 1, 4, 12,  6, -1, L_OK, L_OK, 0, 0 },
};

static struct uloop_timeout health_timer;
static struct blob_buf hb;
static long cpu_total, cpu_idle;      /* jiffies of the previous poll */
static int cpu_ema;                   /* x10, to keep one decimal through the polls */

static void health_load_conf(void)
{
	for (int i = 0; i < H_ITEMS; i++) {
		items[i].warn = items[i].wdef;
		items[i].crit = items[i].cdef;
	}
	items[H_TEMP].warn = thermal_c(1);
	items[H_TEMP].crit = thermal_c(3);
	FILE *f = fopen(HEALTH_CONF, "r");
	char name[32];
	int warn, crit;
	if (!f)
		return;
	while (fscanf(f, "%31s %d %d", name, &warn, &crit) == 3)
		for (int i = 0; i < H_ITEMS; i++)
			if (i != H_TEMP && !strcmp(name, items[i].name)) {
				items[i].warn = warn;
				items[i].crit = crit;
			}
	fclose(f);
}

static int read_cpu_pct(void)
{
	FILE *f = fopen("/proc/stat", "r");
	char line[512];
	if (!f)
		return -1;
	int have = fgets(line, sizeof(line), f) && !strncmp(line, "cpu ", 4);
	fclose(f);
	if (!have)
		return -1;
	int v[10], n = 0, total = 0, idle = 0;
	for (char *p = line + 4; n < 10;) {
		while (*p == ' ')
			p++;
		if (*p == '\0' || *p == '\n')
			break;
		v[n++] = atoi(p);
		while (*p && *p != ' ' && *p != '\n')
			p++;
	}
	for (int i = 0; i < n; i++)
		total += v[i];
	if (n > 3)
		idle = v[3] + (n > 4 ? v[4] : 0);
	int pct = -1;
	if (cpu_total > 0 && total > cpu_total)
		pct = 100 * ((total - cpu_total) - (idle - cpu_idle)) /
		      (total - cpu_total);
	cpu_total = total;
	cpu_idle = idle;
	return pct;
}

static int read_mem_avail_mb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	int kb = -1;
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "MemAvailable:", 13)) {
			kb = atoi(line + 13);
			break;
		}
	fclose(f);
	return kb < 0 ? -1 : kb / 1024;
}

/* relaxed: the item is in an alarm and asks "is it back in range?" */
static int raw_level(const struct hitem *it, int v, int relaxed)
{
	int warn = it->warn + (relaxed ? (it->lower_worse ? it->hyst : -it->hyst) : 0);

	if (it->lower_worse ? v <= it->crit : v >= it->crit)
		return L_CRIT;
	if (it->lower_worse ? v <= warn : v >= warn)
		return L_WARN;
	return L_OK;
}

/* the item shows value v at level raw (already debounced by the caller) */
static void health_apply(struct hitem *it, int raw, int v, long now)
{
	if (v < 0)
		return;                         /* no reading this poll */
	it->value = v;
	if (raw == it->level) {
		it->pend = raw;
		it->pend_n = 0;
		return;
	}
	int prev = it->level;
	it->level = raw;
	it->pend_n = 0;
	it->since = now;
	fprintf(stderr, "sysd: health: %s %s -> %s (%d %s)\n", it->name,
		level_name[prev], level_name[raw], v, it->unit);
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "item", it->name);
	blobmsg_add_string(&evt_b, "level", level_name[raw]);
	blobmsg_add_string(&evt_b, "prev", level_name[prev]);
	blobmsg_add_u32(&evt_b, "value", v);
	blobmsg_add_string(&evt_b, "unit", it->unit);
	ubus_send_event(ctx, "sys.health", evt_b.head);
}

/* v judged against this item's own thresholds, with the ENTER/EXIT debounce */
static void health_update(struct hitem *it, int v, long now)
{
	if (v < 0)
		return;                         /* no reading this poll */
	int raw = raw_level(it, v, it->level > L_OK);
	if (raw == it->level) {
		it->pend = raw;
		it->pend_n = 0;
		it->value = v;
		return;
	}
	if (raw != it->pend) {
		it->pend = raw;
		it->pend_n = 1;
	} else {
		it->pend_n++;
	}
	if (it->pend_n < (raw > it->level ? HEALTH_ENTER : HEALTH_EXIT))
		return;
	health_apply(it, raw, v, now);
}

static void health_tick(struct uloop_timeout *t)
{
	uloop_timeout_set(t, HEALTH_POLL_MS);
	health_load_conf();
	long now = sysd_uptime_s();
	int pct = read_cpu_pct();
	if (pct >= 0)
		cpu_ema = cpu_ema ? cpu_ema + (pct * 10 - cpu_ema) * CPU_EMA_PCT / 100
				  : pct * 10;
	/* the temperature's level is the thermal policy's decision */
	int tl = thermal_level();
	health_apply(&items[H_TEMP], tl >= 3 ? L_CRIT : tl >= 1 ? L_WARN : L_OK,
		     sysd_zone_temp("cpu"), now);
	health_update(&items[H_CPU], cpu_ema ? (cpu_ema + 5) / 10 : -1, now);
	health_update(&items[H_MEM], read_mem_avail_mb(), now);
}

int sysd_health(struct ubus_context *c, struct ubus_object *obj,
		struct ubus_request_data *req, const char *method,
		struct blob_attr *msg)
{
	int worst = L_OK;
	long now = sysd_uptime_s();

	blob_buf_init(&hb, 0);
	void *t = blobmsg_open_table(&hb, "items");
	for (int i = 0; i < H_ITEMS; i++) {
		struct hitem *it = &items[i];
		void *e = blobmsg_open_table(&hb, it->name);
		blobmsg_add_u32(&hb, "value", it->value < 0 ? 0 : it->value);
		blobmsg_add_string(&hb, "unit", it->unit);
		blobmsg_add_string(&hb, "level", level_name[it->level]);
		blobmsg_add_u32(&hb, "warn", it->warn);
		blobmsg_add_u32(&hb, "crit", it->crit);
		blobmsg_add_u32(&hb, "since_s", it->level ? (uint32_t)(now - it->since) : 0);
		if (it->level > worst)
			worst = it->level;
		blobmsg_close_table(&hb, e);
	}
	blobmsg_close_table(&hb, t);
	blobmsg_add_string(&hb, "level", level_name[worst]);
	return ubus_send_reply(c, req, hb.head);
}

int sysd_health_warn_c(void)
{
	health_load_conf();
	return items[H_TEMP].warn;
}

int sysd_health_crit_c(void)
{
	return items[H_TEMP].crit;
}

void health_init(void)
{
	health_load_conf();
	items[H_TEMP].value = sysd_zone_temp("cpu");
	items[H_MEM].value = read_mem_avail_mb();
	read_cpu_pct();                     /* the delta needs a second poll */
	health_timer.cb = health_tick;
	uloop_timeout_set(&health_timer, HEALTH_POLL_MS);
}
