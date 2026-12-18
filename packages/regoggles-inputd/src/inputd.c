/* inputd — reGoggles V881 key gateway.
 * Registers ubus object regoggles.input (contract: docs/api/objects/input.md):
 * the focus stack (LIFO) that gates camera/audio attention, the volatile
 * keymap, synthetic injection, stats, and input.key.<id> events with
 * short/long/double classification. Semantics pinned by
 * sdk/python/tests/test_inputd_semantics.py.
 *
 * Real keys arrive over evdev (/dev/input/event*); this EVT2 build has
 * no gpio-keys yet, so the monitor scans at startup and idles cleanly
 * with no devices (inject works regardless). KEY_POWER (116) long-press
 * bypasses the focus stack by contract — the event always carries an
 * empty focus_owner; sysd subscribes to it for power actions.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <linux/input.h>
#include <regoggles_version.h>

#define STACK_MAX 8
/* INPUTD_KEYMAP_STORE: host integration tests point at a tmpdir */
static const char *keymap_store_path(void)
{
	const char *p = getenv("INPUTD_KEYMAP_STORE");
	return p ? p : "/var/regoggles/keymap";
}
#define LONG_PRESS_MS 500
#define DOUBLE_TAP_MS 400
#define INPUT_DIR "/dev/input"
#define MAX_EVDEVS 4

static struct ubus_context *ctx;
static struct blob_buf b;

/* ── focus stack (LIFO; stack[n-1] owns) ─────────────────────── */

static char stack[STACK_MAX][32];
static int stack_n;

static int stack_find(const char *id)
{
	for (int i = 0; i < stack_n; i++)
		if (!strcmp(stack[i], id))
			return i;
	return -1;
}

/* ── stats ────────────────────────────────────────────────────── */

static uint32_t stat_events, stat_wakeups;
static uint64_t stat_last_ts;

/* ── classification + events ──────────────────────────────────── */

/* per-key state: last short-press ts for double detection, and the
 * pending long-press timer */
struct key_watch {
	int code;
	uint64_t last_short_ns;
	int press_pending;           /* press seen, awaiting release */
	int long_fired;              /* long already emitted for this press */
	struct uloop_timeout long_to;
};

static struct key_watch keys[8];   /* small fixed table */
static int keys_n;

static struct key_watch *key_get(int code)
{
	for (int i = 0; i < keys_n; i++)
		if (keys[i].code == code)
			return &keys[i];
	if (keys_n >= (int)(sizeof(keys) / sizeof(keys[0])))
		return NULL;   /* table full: classify without state */
	memset(&keys[keys_n], 0, sizeof(keys[0]));
	keys[keys_n].code = code;
	return &keys[keys_n++];
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_BOOTTIME, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}

/* Step audio volume by delta_db on KEY_VOLUMEUP / KEY_VOLUMEDOWN short press. */
enum { VG_MUSIC, VG_VOICE, VG_TONE, __VG_MAX };
static const struct blobmsg_policy vol_get_policy[__VG_MAX] = {
	[VG_MUSIC] = { .name = "music_db", .type = BLOBMSG_TYPE_INT32 },
	[VG_VOICE] = { .name = "voice_db", .type = BLOBMSG_TYPE_INT32 },
	[VG_TONE]  = { .name = "tone_db",  .type = BLOBMSG_TYPE_INT32 },
};

struct vol_cur { int ok, music, voice, tone; };

static void vol_get_cb(struct ubus_request *r, int type, struct blob_attr *msg)
{
	struct vol_cur *v = r->priv;
	struct blob_attr *tb[__VG_MAX] = { 0 };

	(void)type;
	if (!msg)
		return;
	blobmsg_parse(vol_get_policy, __VG_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[VG_MUSIC] && tb[VG_VOICE] && tb[VG_TONE]) {
		v->music = (int)blobmsg_get_u32(tb[VG_MUSIC]);
		v->voice = (int)blobmsg_get_u32(tb[VG_VOICE]);
		v->tone  = (int)blobmsg_get_u32(tb[VG_TONE]);
		v->ok = 1;
	}
}

static int clamp_db(int db)
{
	if (db < -96) return -96;
	if (db > -12) return -12;
	return db;
}

static void volume_step(int delta_db)
{
	uint32_t id;
	struct blob_buf q = { 0 };
	struct vol_cur v = { 0 };

	if (!ctx || ubus_lookup_id(ctx, "regoggles.audio", &id) != 0)
		return;
	blob_buf_init(&q, 0);
	ubus_invoke(ctx, id, "audio.volume.get", q.head, vol_get_cb, &v, 500);
	if (!v.ok) {
		blob_buf_free(&q);
		return;
	}
	blob_buf_init(&q, 0);
	blobmsg_add_u32(&q, "music_db", (uint32_t)clamp_db(v.music + delta_db));
	blobmsg_add_u32(&q, "voice_db", (uint32_t)clamp_db(v.voice + delta_db));
	blobmsg_add_u32(&q, "tone_db",  (uint32_t)clamp_db(v.tone  + delta_db));
	ubus_invoke(ctx, id, "audio.volume.set", q.head, NULL, NULL, 500);
	blob_buf_free(&q);
}

static void emit_key(int code, const char *action, uint64_t ts_ns)
{
	const char *owner = stack_n ? stack[stack_n - 1] : "";

	stat_events++;
	if (!stack_n)
		stat_wakeups++;
	stat_last_ts = ts_ns;

	char evname[48];
	snprintf(evname, sizeof(evname), "input.key.%d", code);

	struct blob_buf eb;
	memset(&eb, 0, sizeof(eb));
	blob_buf_init(&eb, 0);
	blobmsg_add_u32(&eb, "id", code);
	blobmsg_add_string(&eb, "action", action);
	blobmsg_add_u64(&eb, "ts_ns", ts_ns);
	/* KEY_POWER bypasses the stack: report no owner regardless */
	blobmsg_add_string(&eb, "focus_owner", code == KEY_POWER ? "" : owner);
	ubus_send_event(ctx, evname, eb.head);
	blob_buf_free(&eb);

	if (!strcmp(action, "short") || !strcmp(action, "double")) {
		if (code == KEY_VOLUMEUP)
			volume_step(6);
		else if (code == KEY_VOLUMEDOWN)
			volume_step(-6);
	}
}

static void long_press_cb(struct uloop_timeout *t)
{
	struct key_watch *k = container_of(t, struct key_watch, long_to);
	if (!k->press_pending)
		return;
	k->long_fired = 1;
	emit_key(k->code, "long", now_ns());
}

/* press/release/tap pipeline (from inject and evdev alike) */
static void key_press(int code)
{
	struct key_watch *k = key_get(code);
	if (!k)
		return;
	k->press_pending = 1;
	k->long_fired = 0;
	k->long_to.cb = long_press_cb;
	uloop_timeout_set(&k->long_to, LONG_PRESS_MS);
}

static void key_release(int code)
{
	struct key_watch *k = key_get(code);
	uint64_t ts = now_ns();
	if (k) {
		uloop_timeout_cancel(&k->long_to);
		if (k->long_fired) {
			/* the press already reported long; release is silent */
			k->press_pending = k->long_fired = 0;
			return;
		}
		k->press_pending = 0;
	}
	/* short or double: same key short again inside the window */
	const char *action = "short";
	if (k && k->last_short_ns &&
	    ts - k->last_short_ns <= (uint64_t)DOUBLE_TAP_MS * 1000000ULL)
		action = "double";
	if (k)
		k->last_short_ns = ts;
	emit_key(code, action, ts);
}

/* ── evdev monitor (no devices on this EVT2 build: scans, idles) ── */

struct evdev {
	struct uloop_fd ufd;
	char name[32];
};

static struct evdev evdevs[MAX_EVDEVS];
static int evdev_n;
static struct uloop_timeout evdev_rescan_to;

static void evdev_cb(struct uloop_fd *ufd, unsigned int events)
{
	struct evdev *ev = container_of(ufd, struct evdev, ufd);
	struct input_event ie;
	while (read(ev->ufd.fd, &ie, sizeof(ie)) == (ssize_t)sizeof(ie)) {
		if (ie.type != EV_KEY)
			continue;
		if (ie.value == 1)
			key_press(ie.code);
		else if (ie.value == 0)
			key_release(ie.code);
		/* value 2 = repeat: ignored */
	}
}

static int evdev_has(const char *name)
{
	for (int i = 0; i < evdev_n; i++)
		if (!strcmp(evdevs[i].name, name))
			return 1;
	return 0;
}

static void evdev_scan(void)
{
	DIR *d = opendir(INPUT_DIR);
	int added = 0;
	if (!d)
		return;
	struct dirent *ent;
	while ((ent = readdir(d)) && evdev_n < MAX_EVDEVS) {
		if (strncmp(ent->d_name, "event", 5) || evdev_has(ent->d_name))
			continue;
		char path[64];
		snprintf(path, sizeof(path), INPUT_DIR "/%s", ent->d_name);
		int fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;
		snprintf(evdevs[evdev_n].name, sizeof(evdevs[evdev_n].name), "%s", ent->d_name);
		evdevs[evdev_n].ufd.fd = fd;
		evdevs[evdev_n].ufd.cb = evdev_cb;
		uloop_fd_add(&evdevs[evdev_n].ufd, ULOOP_READ);
		evdev_n++;
		added++;
	}
	closedir(d);
	if (added)
		fprintf(stderr, "inputd: %d evdev device(s)\n", evdev_n);
}

static void evdev_rescan_cb(struct uloop_timeout *t)
{
	evdev_scan();
	if (evdev_n < 3)
		uloop_timeout_set(t, 3000);
}

/* ── keymap (volatile store, sysd.config pattern) ─────────────── */

static int keymap_store(const char *code, const char *action)
{
	char tmp[192];
	snprintf(tmp, sizeof(tmp), "%s.tmp", keymap_store_path());
	FILE *in = fopen(keymap_store_path(), "r");
	FILE *out = fopen(tmp, "w");
	if (!out)
		return -1;
	char line[256], want[192];
	snprintf(want, sizeof(want), "%s=", code);
	size_t wl = strlen(want);
	int replaced = 0;
	if (in) {
		while (fgets(line, sizeof(line), in)) {
			if (!strncmp(line, want, wl)) {
				fprintf(out, "%s=%s\n", code, action);
				replaced = 1;
			} else {
				fputs(line, out);
			}
		}
		fclose(in);
	}
	if (!replaced)
		fprintf(out, "%s=%s\n", code, action);
	fclose(out);
	return rename(tmp, keymap_store_path());
}

/* ── ubus methods ─────────────────────────────────────────────── */

enum { ACQ_ID, ACQ_MASK, __ACQ_MAX };
static const struct blobmsg_policy acquire_policy[] = {
	[ACQ_ID]   = { .name = "id",       .type = BLOBMSG_TYPE_STRING },
	[ACQ_MASK] = { .name = "key_mask", .type = BLOBMSG_TYPE_INT32 },
};

static int inputd_acquire(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__ACQ_MAX];
	blobmsg_parse(acquire_policy, __ACQ_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[ACQ_ID])
		return UBUS_STATUS_INVALID_ARGUMENT;

	const char *id = blobmsg_get_string(tb[ACQ_ID]);
	if (!id[0] || strlen(id) >= sizeof(stack[0]))
		return UBUS_STATUS_INVALID_ARGUMENT;

	const char *prev = stack_n ? stack[stack_n - 1] : "";
	if (stack_find(id) < 0) {
		if (stack_n >= STACK_MAX)
			return UBUS_STATUS_INVALID_ARGUMENT;  /* busy-style */
		snprintf(stack[stack_n++], sizeof(stack[0]), "%s", id);
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "granted", 1);
	blobmsg_add_string(&b, "prev", prev);
	if (tb[ACQ_MASK])
		blobmsg_add_u32(&b, "key_mask", blobmsg_get_u32(tb[ACQ_MASK]));
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { REL_ID, __REL_MAX };
static const struct blobmsg_policy release_policy[] = {
	[REL_ID] = { .name = "id", .type = BLOBMSG_TYPE_STRING },
};

static int inputd_release(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__REL_MAX];
	blobmsg_parse(release_policy, __REL_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[REL_ID])
		return UBUS_STATUS_INVALID_ARGUMENT;

	const char *id = blobmsg_get_string(tb[REL_ID]);
	int idx = stack_find(id);
	if (idx < 0)
		return UBUS_STATUS_NOT_FOUND;
	memmove(&stack[idx], &stack[idx + 1],
		(stack_n - idx - 1) * sizeof(stack[0]));
	stack_n--;

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int inputd_get_focus(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req,
			    const char *method, struct blob_attr *msg)
{
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "owner", stack_n ? stack[stack_n - 1] : "");
	void *arr = blobmsg_open_array(&b, "stack");
	for (int i = stack_n - 1; i >= 0; i--)
		blobmsg_add_string(&b, NULL, stack[i]);
	blobmsg_close_array(&b, arr);
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { INJ_TYPE, INJ_ID, INJ_ACTION, __INJ_MAX };
static const struct blobmsg_policy inject_policy[] = {
	[INJ_TYPE]   = { .name = "type",   .type = BLOBMSG_TYPE_STRING },
	[INJ_ID]     = { .name = "id",     .type = BLOBMSG_TYPE_INT32 },
	[INJ_ACTION] = { .name = "action", .type = BLOBMSG_TYPE_STRING },
};

static int inputd_inject(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__INJ_MAX];
	blobmsg_parse(inject_policy, __INJ_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[INJ_TYPE] || !tb[INJ_ID] || !tb[INJ_ACTION])
		return UBUS_STATUS_INVALID_ARGUMENT;

	const char *type = blobmsg_get_string(tb[INJ_TYPE]);
	const char *action = blobmsg_get_string(tb[INJ_ACTION]);
	int id = blobmsg_get_u32(tb[INJ_ID]);

	if (strcmp(type, "key"))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (!strcmp(action, "press")) {
		key_press(id);
	} else if (!strcmp(action, "release")) {
		key_release(id);
	} else if (!strcmp(action, "tap")) {
		/* synthetic shortcut: classify as a short/double right away */
		key_release(id);
	} else {
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int inputd_keymap_get(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req,
			     const char *method, struct blob_attr *msg)
{
	blob_buf_init(&b, 0);
	void *t = blobmsg_open_table(&b, "keymap");
	FILE *f = fopen(keymap_store_path(), "r");
	if (f) {
		char line[256];
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = '\0';
			char *eq = strchr(line, '=');
			if (!eq)
				continue;
			*eq = '\0';
			blobmsg_add_string(&b, line, eq + 1);
		}
		fclose(f);
	}
	blobmsg_close_table(&b, t);
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { KM_MAP, __KM_MAX };
static const struct blobmsg_policy keymap_policy[] = {
	[KM_MAP] = { .name = "keymap", .type = BLOBMSG_TYPE_TABLE },
};

static int inputd_keymap_set(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req,
			     const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__KM_MAX];
	blobmsg_parse(keymap_policy, __KM_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[KM_MAP])
		return UBUS_STATUS_INVALID_ARGUMENT;

	struct blob_attr *cur;
	int rem;
	blobmsg_for_each_attr(cur, tb[KM_MAP], rem) {
		if (blobmsg_type(cur) != BLOBMSG_TYPE_STRING)
			return UBUS_STATUS_INVALID_ARGUMENT;
		keymap_store(blobmsg_name(cur), blobmsg_get_string(cur));
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int inputd_stats(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "events_total", stat_events);
	blobmsg_add_u32(&b, "wakeups", stat_wakeups);
	blobmsg_add_u64(&b, "last_event_ts_ns", stat_last_ts);   /* boottime */
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* ── registration ─────────────────────────────────────────────── */

static const struct ubus_method inputd_methods[] = {
	UBUS_METHOD("input.acquire.focus", inputd_acquire, acquire_policy),
	UBUS_METHOD("input.release.focus", inputd_release, release_policy),
	UBUS_METHOD_NOARG("input.get.focus", inputd_get_focus),
	UBUS_METHOD("input.inject", inputd_inject, inject_policy),
	UBUS_METHOD_NOARG("input.keymap.get", inputd_keymap_get),
	UBUS_METHOD("input.keymap.set", inputd_keymap_set, keymap_policy),
	UBUS_METHOD_NOARG("input.stats", inputd_stats),
};

static struct ubus_object_type inputd_type =
	UBUS_OBJECT_TYPE("regoggles.input", inputd_methods);

static struct ubus_object inputd_obj = {
	.name = "regoggles.input",
	.type = &inputd_type,
	.methods = inputd_methods,
	.n_methods = ARRAY_SIZE(inputd_methods),
};

static void conn_lost(struct ubus_context *c)
{
	fprintf(stderr, "inputd: ubus connection LOST, exiting\n");
	uloop_end();
}

int main(void)
{
	regoggles_version_publish("regoggles-inputd");
	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	uloop_init();

	mkdir("/var/regoggles", 0755);
	evdev_scan();
	if (evdev_n < 3) {
		evdev_rescan_to.cb = evdev_rescan_cb;
		uloop_timeout_set(&evdev_rescan_to, 3000);
	}

	int tries = 0;
	do {
		/* ubusd's socket may not exist yet when the S-scripts run at
		 * boot (observed on EVT2: S51-S53 race ubusd startup) — retry
		 * briefly instead of exiting.
		 * REGOGGLES_UBUS_SOCK: host tests point at a test ubusd. */
		ctx = ubus_connect(getenv("REGOGGLES_UBUS_SOCK"));
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "inputd: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ctx->connection_lost = conn_lost;
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &inputd_obj)) {
		fprintf(stderr, "inputd: ubus_add_object failed\n"); return 1;
	}
	uloop_run();
	ubus_free(ctx);
	uloop_done();
	return 0;
}
