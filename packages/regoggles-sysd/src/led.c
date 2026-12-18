/* led.c — indicator policy and persisted brightness config (regoggles.system).
 * Owns regoggles:green (boot/thermal/factory-reset) and wq:white (camera/record/
 * BT-pairing/factory-reset) via software uloop timers (kernel LEDS_TRIGGERS off).
 * Brightness defaults (0..255, scaled to each LED's max_brightness) persist in
 * /etc/regoggles/led.conf. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>

#include "sysd.h"

#define LED_CONF "/etc/regoggles/led.conf"
#define LED_GREEN "regoggles:green"
#define LED_WHITE "wq:white"

enum { L_GREEN = 0, L_WHITE = 1 };
enum { PAT_OFF = 0, PAT_ON, PAT_SLOW, PAT_FAST, PAT_DOUBLE, PAT_SYNC_FAST };
enum { MAN_AUTO = -1, MAN_OFF = 0, MAN_ON = 1, MAN_BLINK = 2, MAN_HEARTBEAT = 3 };

static const char *const led_names[2] = { LED_GREEN, LED_WHITE };
static int cfg_br[2] = { 255, 255 };      /* persisted 0..255 */
static int max_br[2] = { -1, -1 };        /* cached /sys/class/leds/.../max_brightness */
static int last_hw[2] = { -1, -1 };       /* last written raw brightness */

static int st_thermal;                    /* 0..4 */
static int st_bt_pairing;                 /* 0/1 */
static int st_cam_active;                 /* 0/1 */
static int st_cam_rec;                    /* 0/1 */
static int st_cam_photo;                  /* 0/1 */
static int st_cam_auto = 1;               /* 0/1 */
static int st_factory;                    /* 0/1 */
static int st_shutdown;                   /* 0/1: off for good, nothing relights */

static int man_mode[2] = { MAN_AUTO, MAN_AUTO };
static int man_br[2] = { -1, -1 };

static int cur_pat[2] = { PAT_OFF, PAT_OFF };
static int pat_step[2];
static struct uloop_timeout led_to[2];
static struct ubus_event_handler cam_ev;
static struct blob_buf lb;

static int led_idx(const char *name)
{
	if (!strcmp(name, LED_GREEN))
		return L_GREEN;
	if (!strcmp(name, LED_WHITE))
		return L_WHITE;
	return -1;
}

static int read_max_br(const char *name)
{
	char p[160], v[16];
	int m;

	snprintf(p, sizeof(p), "/sys/class/leds/%s/max_brightness", name);
	sysd_read_line(p, v, sizeof(v), "255");
	m = atoi(v);
	return m > 0 ? m : 255;
}

static int scale_br(int val255, int maxb)
{
	if (val255 <= 0)
		return 0;
	if (val255 >= 255)
		return maxb;
	int out = (val255 * maxb + 127) / 255;
	return out < 1 ? 1 : out;
}

static int write_raw(const char *name, int raw)
{
	char p[160];
	FILE *f;

	snprintf(p, sizeof(p), "/sys/class/leds/%s/brightness", name);
	f = fopen(p, "w");
	if (!f)
		return -1;
	fprintf(f, "%d", raw);
	fclose(f);
	return 0;
}

static void write_known(int idx, int val255)
{
	if (max_br[idx] <= 0)
		max_br[idx] = read_max_br(led_names[idx]);
	int raw = scale_br(val255, max_br[idx]);
	if (raw == last_hw[idx])
		return;
	if (write_raw(led_names[idx], raw) == 0)
		last_hw[idx] = raw;
}

static void led_conf_load(void)
{
	FILE *f = fopen(LED_CONF, "r");
	char line[64];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		int v;
		if (sscanf(line, "green=%d", &v) == 1 && v >= 0 && v <= 255)
			cfg_br[L_GREEN] = v;
		else if (sscanf(line, "white=%d", &v) == 1 && v >= 0 && v <= 255)
			cfg_br[L_WHITE] = v;
	}
	fclose(f);
}

static void led_conf_save(void)
{
	FILE *f = fopen(LED_CONF ".tmp", "w");

	if (!f)
		return;
	fprintf(f, "green=%d\nwhite=%d\n", cfg_br[L_GREEN], cfg_br[L_WHITE]);
	fclose(f);
	rename(LED_CONF ".tmp", LED_CONF);
}

static int want_pattern(int idx, int *br_out)
{
	*br_out = cfg_br[idx];
	if (st_shutdown)
		return PAT_OFF;
	if (st_factory)
		return PAT_SYNC_FAST;
	if (st_thermal >= 4)
		return PAT_SYNC_FAST;  /* too hot: the shutdown warning */

	if (man_mode[idx] != MAN_AUTO) {
		if (man_br[idx] >= 0)
			*br_out = man_br[idx];
		switch (man_mode[idx]) {
		case MAN_OFF:       return PAT_OFF;
		case MAN_ON:        return PAT_ON;
		case MAN_BLINK:     return PAT_SLOW;
		case MAN_HEARTBEAT: return PAT_DOUBLE;
		}
	}

	if (idx == L_GREEN) {
		if (st_thermal >= 2)
			return PAT_FAST;
		return PAT_OFF;
	}

	/* white LED: never switched off while recording — the companion
	 * refuses that while it captures audio (the blink spammed -16) */
	if (st_cam_auto) {
		if (st_cam_photo || st_cam_rec || st_cam_active)
			return PAT_ON;
	}
	if (st_bt_pairing)
		return PAT_DOUBLE;
	return PAT_OFF;
}

static int pat_delay_ms(int pat, int step, int *on)
{
	switch (pat) {
	case PAT_SLOW:
		*on = (step % 2) == 0;
		return 800;
	case PAT_FAST:
		*on = (step % 2) == 0;
		return 200;
	case PAT_SYNC_FAST:
		*on = (step % 2) == 0;
		return 150;
	case PAT_DOUBLE: {
		static const int ms[4] = { 120, 120, 120, 1140 };
		int k = step % 4;
		*on = (k == 0 || k == 2);
		return ms[k];
	}
	default:
		*on = 0;
		return 0;
	}
}

static void led_tick(struct uloop_timeout *t)
{
	int idx = (t == &led_to[L_WHITE]) ? L_WHITE : L_GREEN;
	int br = 0;
	int pat = want_pattern(idx, &br);

	if (pat == PAT_OFF || pat == PAT_ON) {
		write_known(idx, pat == PAT_ON ? br : 0);
		return;
	}
	int on = 0;
	int ms = pat_delay_ms(pat, pat_step[idx]++, &on);
	write_known(idx, on ? br : 0);
	if (ms > 0)
		uloop_timeout_set(&led_to[idx], ms);
}

static void led_apply_one(int idx, int force_restart)
{
	int br = 0;
	int pat = want_pattern(idx, &br);

	if (!force_restart && pat == cur_pat[idx] && pat != PAT_ON && pat != PAT_OFF)
		return;

	cur_pat[idx] = pat;
	uloop_timeout_cancel(&led_to[idx]);
	pat_step[idx] = 0;

	if (pat == PAT_OFF) {
		write_known(idx, 0);
	} else if (pat == PAT_ON) {
		write_known(idx, br);
	} else {
		led_tick(&led_to[idx]);
	}
}

static void led_refresh_all(int force_restart)
{
	led_apply_one(L_GREEN, force_restart);
	led_apply_one(L_WHITE, force_restart);
}

void led_set_thermal(int level)
{
	int was_hot = st_thermal >= 4;

	if (level == st_thermal)
		return;
	st_thermal = level;
	man_mode[L_GREEN] = MAN_AUTO;
	if (was_hot || level >= 4) {   /* the shutdown warning is both LEDs */
		man_mode[L_WHITE] = MAN_AUTO;
		led_refresh_all(1);
		return;
	}
	led_apply_one(L_GREEN, 0);
}

void led_set_bt_pairing(int open)
{
	int v = open ? 1 : 0;
	if (v == st_bt_pairing)
		return;
	st_bt_pairing = v;
	man_mode[L_WHITE] = MAN_AUTO;
	led_apply_one(L_WHITE, 0);
}

void led_set_factory_reset(int on)
{
	st_factory = on ? 1 : 0;
	man_mode[L_GREEN] = MAN_AUTO;
	man_mode[L_WHITE] = MAN_AUTO;
	led_refresh_all(1);
}

/* Shutdown or reboot: both indicators off before the board goes down. The
 * white one is the companion's pin and it keeps the last command it was
 * given, so nothing may be left for later state changes to relight. */
void led_set_shutdown(void)
{
	st_shutdown = 1;
	uloop_timeout_cancel(&led_to[L_GREEN]);
	uloop_timeout_cancel(&led_to[L_WHITE]);
	cur_pat[L_GREEN] = PAT_OFF;
	cur_pat[L_WHITE] = PAT_OFF;
	last_hw[L_GREEN] = -1;
	last_hw[L_WHITE] = -1;
	write_known(L_GREEN, 0);
	write_known(L_WHITE, 0);
}

enum { CE_RUN, CE_REC, CE_PHOTO, CE_AUTO, __CE_MAX };
static const struct blobmsg_policy cam_ev_policy[__CE_MAX] = {
	[CE_RUN]   = { .name = "running",   .type = BLOBMSG_TYPE_BOOL },
	[CE_REC]   = { .name = "recording", .type = BLOBMSG_TYPE_BOOL },
	[CE_PHOTO] = { .name = "photo",     .type = BLOBMSG_TYPE_BOOL },
	[CE_AUTO]  = { .name = "led_auto",  .type = BLOBMSG_TYPE_BOOL },
};

static void cam_ev_cb(struct ubus_context *c, struct ubus_event_handler *ev,
		      const char *type, struct blob_attr *msg)
{
	struct blob_attr *tb[__CE_MAX] = { 0 };

	(void)c; (void)ev; (void)type;
	blobmsg_parse(cam_ev_policy, __CE_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[CE_RUN])
		st_cam_active = blobmsg_get_bool(tb[CE_RUN]) ? 1 : 0;
	if (tb[CE_REC])
		st_cam_rec = blobmsg_get_bool(tb[CE_REC]) ? 1 : 0;
	if (tb[CE_PHOTO])
		st_cam_photo = blobmsg_get_bool(tb[CE_PHOTO]) ? 1 : 0;
	if (tb[CE_AUTO])
		st_cam_auto = blobmsg_get_bool(tb[CE_AUTO]) ? 1 : 0;
	man_mode[L_WHITE] = MAN_AUTO;
	led_apply_one(L_WHITE, 0);
}

void led_init(void)
{
	led_conf_load();
	led_to[L_GREEN].cb = led_tick;
	led_to[L_WHITE].cb = led_tick;
	memset(&cam_ev, 0, sizeof(cam_ev));
	cam_ev.cb = cam_ev_cb;
	if (ctx)
		ubus_register_event_handler(ctx, &cam_ev, "camera.state");
}

/* ── ubus methods ────────────────────────────────────────────────── */

int sysd_led_list(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg)
{
	const char *dir = "/sys/class/leds";
	DIR *d = opendir(dir);

	(void)obj; (void)method; (void)msg;
	if (!d)
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&lb, 0);
	void *arr = blobmsg_open_array(&lb, "leds");
	struct dirent *ent;
	int n = 0;

	while ((ent = readdir(d))) {
		if (ent->d_name[0] == '.')
			continue;
		char p[192], v[16];
		snprintf(p, sizeof(p), "%s/%s/brightness", dir, ent->d_name);
		sysd_read_line(p, v, sizeof(v), "0");
		int raw = atoi(v);
		int mb = read_max_br(ent->d_name);
		int br255 = (mb > 0 && raw > 0) ? (raw * 255 + mb / 2) / mb : 0;
		if (br255 > 255)
			br255 = 255;

		void *t = blobmsg_open_table(&lb, "");
		blobmsg_add_string(&lb, "name", ent->d_name);
		blobmsg_add_u8(&lb, "on", raw > 0);
		blobmsg_add_u32(&lb, "brightness", br255);
		blobmsg_add_u32(&lb, "max_brightness", mb);
		int idx = led_idx(ent->d_name);
		if (idx >= 0) {
			blobmsg_add_u32(&lb, "default_brightness", cfg_br[idx]);
			const char *mode = "off";
			switch (cur_pat[idx]) {
			case PAT_ON:        mode = "on"; break;
			case PAT_SLOW:      mode = "blink"; break;
			case PAT_FAST:      mode = "fast_blink"; break;
			case PAT_DOUBLE:    mode = "double_blink"; break;
			case PAT_SYNC_FAST: mode = "factory_reset"; break;
			}
			blobmsg_add_string(&lb, "mode", mode);
		}
		blobmsg_close_table(&lb, t);
		n++;
	}
	closedir(d);
	blobmsg_close_array(&lb, arr);
	blobmsg_add_u32(&lb, "count", n);
	void *ct = blobmsg_open_table(&lb, "config");
	blobmsg_add_u32(&lb, "green", cfg_br[L_GREEN]);
	blobmsg_add_u32(&lb, "white", cfg_br[L_WHITE]);
	blobmsg_close_table(&lb, ct);
	return ubus_send_reply(c, req, lb.head);
}

enum { LED_STATE, LED_NAME, LED_BRIGHT, __LED_MAX };
const struct blobmsg_policy led_policy[__LED_MAX] = {
	[LED_STATE]  = { .name = "state",      .type = BLOBMSG_TYPE_STRING },
	[LED_NAME]   = { .name = "name",       .type = BLOBMSG_TYPE_STRING },
	[LED_BRIGHT] = { .name = "brightness", .type = BLOBMSG_TYPE_INT32 },
};

int sysd_led_set(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg)
{
	struct blob_attr *tb[__LED_MAX] = { 0 };

	(void)obj; (void)method;
	blobmsg_parse(led_policy, __LED_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[LED_STATE])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *state = blobmsg_get_string(tb[LED_STATE]);
	const char *name = tb[LED_NAME] ? blobmsg_get_string(tb[LED_NAME]) : LED_GREEN;
	if (!name[0] || strlen(name) > 64 || strchr(name, '/') || strstr(name, ".."))
		return UBUS_STATUS_INVALID_ARGUMENT;

	int bright = -1;
	if (tb[LED_BRIGHT]) {
		int v = (int)blobmsg_get_u32(tb[LED_BRIGHT]);
		if (v < 0 || v > 255)
			return UBUS_STATUS_INVALID_ARGUMENT;
		bright = v;
	}

	int mode;
	if (!strcmp(state, "on"))
		mode = MAN_ON;
	else if (!strcmp(state, "off"))
		mode = MAN_OFF;
	else if (!strcmp(state, "blink"))
		mode = MAN_BLINK;
	else if (!strcmp(state, "heartbeat"))
		mode = MAN_HEARTBEAT;
	else if (!strcmp(state, "auto"))
		mode = MAN_AUTO;
	else
		return UBUS_STATUS_INVALID_ARGUMENT;

	char p[160];
	snprintf(p, sizeof(p), "/sys/class/leds/%s", name);
	if (access(p, F_OK) != 0)
		return UBUS_STATUS_NOT_FOUND;

	int idx = led_idx(name);
	if (idx >= 0) {
		man_mode[idx] = mode;
		man_br[idx] = bright;
		last_hw[idx] = -1;
		led_apply_one(idx, 1);
	} else {
		if (mode == MAN_BLINK || mode == MAN_HEARTBEAT)
			return UBUS_STATUS_NOT_SUPPORTED;
		int mb = read_max_br(name);
		int raw = (mode == MAN_OFF) ? 0 : scale_br(bright >= 0 ? bright : 255, mb);
		if (write_raw(name, raw) != 0)
			return UBUS_STATUS_UNKNOWN_ERROR;
	}

	blob_buf_init(&lb, 0);
	blobmsg_add_string(&lb, "name", name);
	blobmsg_add_string(&lb, "state", state);
	if (idx >= 0)
		blobmsg_add_u32(&lb, "brightness", bright >= 0 ? bright : cfg_br[idx]);
	return ubus_send_reply(c, req, lb.head);
}

enum { LC_GREEN, LC_WHITE, __LC_MAX };
const struct blobmsg_policy led_config_policy[__LC_MAX] = {
	[LC_GREEN] = { .name = "green", .type = BLOBMSG_TYPE_INT32 },
	[LC_WHITE] = { .name = "white", .type = BLOBMSG_TYPE_INT32 },
};

int sysd_led_config(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct blob_attr *tb[__LC_MAX] = { 0 };
	int changed = 0;

	(void)obj; (void)method;
	blobmsg_parse(led_config_policy, __LC_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[LC_GREEN]) {
		int v = (int)blobmsg_get_u32(tb[LC_GREEN]);
		if (v < 0 || v > 255)
			return UBUS_STATUS_INVALID_ARGUMENT;
		cfg_br[L_GREEN] = v;
		changed = 1;
	}
	if (tb[LC_WHITE]) {
		int v = (int)blobmsg_get_u32(tb[LC_WHITE]);
		if (v < 0 || v > 255)
			return UBUS_STATUS_INVALID_ARGUMENT;
		cfg_br[L_WHITE] = v;
		changed = 1;
	}
	if (changed) {
		led_conf_save();
		last_hw[L_GREEN] = -1;
		last_hw[L_WHITE] = -1;
		led_refresh_all(0);
		blob_buf_init(&evt_b, 0);
		blobmsg_add_u32(&evt_b, "green", cfg_br[L_GREEN]);
		blobmsg_add_u32(&evt_b, "white", cfg_br[L_WHITE]);
		ubus_send_event(ctx, "sys.led.config", evt_b.head);
	}
	blob_buf_init(&lb, 0);
	blobmsg_add_u32(&lb, "green", cfg_br[L_GREEN]);
	blobmsg_add_u32(&lb, "white", cfg_br[L_WHITE]);
	return ubus_send_reply(c, req, lb.head);
}
