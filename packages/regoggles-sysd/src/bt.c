/* bt.c — Bluetooth pairing window on the WQ7036 companion (regoggles.bt).
 * The kernel driver (wq7036) carries the WQ's BT_PAIR_CTL request in one
 * sysfs file, bt_pair_window: a write opens ("<seconds>"), closes ("0") or
 * clears ("clear") the window, a read queries it:
 * "open=%u auto=%u window_s=%u remaining=%u". The request is a synchronous
 * UART round trip: milliseconds normally, at most the driver's 0.8 s
 * timeout when the WQ does not answer. Contract: docs/api/index.md.
 *
 * The rest of the Bluetooth control surface (advertising on/off, name,
 * classic visibility) and the coprocessor's capability/status block go
 * through /dev/wq_ctl — the driver's generic CTRL passthrough: a write
 * {cmd, payload} is the synchronous round trip, the read brings
 * {result, body}. The WQ result code becomes the ubus status. The pairing
 * window keeps its sysfs file (it predates the passthrough).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>

#include "auth.h"
#include "sysd.h"

#define WQ_DRV_DIR "/sys/bus/serial/drivers/wq7036"
#define BT_WINDOW_DEFAULT_S 120
#define BT_WINDOW_MAX_S 255
#define WQ_CTL_DEV "/dev/wq_ctl"
#define WQ_CTRL_AUDIO_ALGO_PARAM_SET	0x10	/* {param_id, flags, val:i16 LE} */
#define WQ_CTRL_BT_CTL		0x13	/* {action, arg_len, arg[]} -> {action, state} */
#define WQ_CTRL_CAP_QUERY	0x14	/* -> 30 B: proto, fw, caps, heap, fault, uptime, enc, audio, bt */
#define WQ_CTRL_MAC_QUERY	0x16	/* -> 6 B: the companion's BT address, written order */
#define WQ_CTRL_CHIP_ID_QUERY	0x17	/* -> 8 B: the companion chip's unique ID (fw 2026120704+) */
#define BT_NAME_MAX		20	/* printable ASCII, WQ protocol */

#define WQ_OK			0x00
#define WQ_ERR_PARAM		0x01
#define WQ_ERR_NOT_SUPPORT	0x02
#define WQ_ERR_BUSY		0x03
#define WQ_ERR_TIMEOUT		0x04
#define WQ_ERR_STATE		0x05

static struct blob_buf b;

/* path of the driver's bt_pair_window; "" when this kernel has none */
static void pair_window_path(char *out, size_t len)
{
	DIR *d = opendir(WQ_DRV_DIR);
	struct dirent *ent;

	out[0] = '\0';
	if (!d)
		return;
	while ((ent = readdir(d))) {
		char p[320];

		if (ent->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s/bt_pair_window", WQ_DRV_DIR,
			 ent->d_name);
		if (access(p, F_OK) == 0) {
			snprintf(out, len, "%s", p);
			break;
		}
	}
	closedir(d);
}

/* driver errno -> ubus status (the gateway turns it into the HTTP code) */
static int pair_errno(int e)
{
	switch (e) {
	case ETIMEDOUT:
		return UBUS_STATUS_CONNECTION_FAILED;   /* WQ did not answer */
	case EPERM:
		return UBUS_STATUS_NO_DATA;             /* WQ: wrong state */
	case ENOENT:                               /* driver without the file */
	case EOPNOTSUPP:
		return UBUS_STATUS_NOT_SUPPORTED;
	case EINVAL:
		return UBUS_STATUS_INVALID_ARGUMENT;
	default:
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
}

static int pair_write(const char *value)
{
	char p[320];
	size_t len = strlen(value);
	int fd, e;
	ssize_t n;

	pair_window_path(p, sizeof(p));
	if (!p[0])
		return UBUS_STATUS_NOT_SUPPORTED;
	fd = open(p, O_WRONLY);
	if (fd < 0)
		return pair_errno(errno);
	n = write(fd, value, len);
	e = errno;
	close(fd);
	if (n != (ssize_t)len)
		return pair_errno(n < 0 ? e : EIO);
	return 0;
}

static int pair_query(int *is_open, int *is_auto, int *window_s,
		      int *remaining_s)
{
	char p[320], line[128];
	int fd, e;
	ssize_t n;
	unsigned o = 0, a = 0, w = 0, r = 0;

	pair_window_path(p, sizeof(p));
	if (!p[0])
		return UBUS_STATUS_NOT_SUPPORTED;
	fd = open(p, O_RDONLY);
	if (fd < 0)
		return pair_errno(errno);
	n = read(fd, line, sizeof(line) - 1);
	e = errno;
	close(fd);
	if (n <= 0)
		return pair_errno(n < 0 ? e : EIO);
	line[n] = '\0';
	if (sscanf(line, "open=%u auto=%u window_s=%u remaining=%u",
		   &o, &a, &w, &r) != 4)
		return UBUS_STATUS_UNKNOWN_ERROR;
	*is_open = o != 0;
	*is_auto = a != 0;
	*window_s = (int)w;
	*remaining_s = (int)r;
	return 0;
}

static void add_state(int open, int auto_open, int window_s, int remaining_s)
{
	blobmsg_add_u8(&b, "open", open);
	blobmsg_add_u8(&b, "auto", auto_open);
	blobmsg_add_u32(&b, "window_s", window_s);
	blobmsg_add_u32(&b, "remaining_s", remaining_s);
	/* paired device present: the WQ auto-opens the window only while no
	 * device is paired, so auto == unpaired (paired-list query is T1) */
	blobmsg_add_u8(&b, "paired", !auto_open);
}

/* the driver's bt_status sysfs (CTRL 0x0B): one line of key=value tokens.
 * Each read is a WQ round trip — callers are user actions, never a poll. */
static void add_link_state(void)
{
	char p[320], line[192], *tok, *save;
	int fd;
	ssize_t n;
	static const char *states[] = {"idle", "connecting", "connected"};

	pair_window_path(p, sizeof(p));
	if (!p[0])
		return;
	p[strlen(p) - strlen("bt_pair_window")] = '\0';
	strncat(p, "bt_status", sizeof(p) - strlen(p) - 1);
	fd = open(p, O_RDONLY);
	if (fd < 0)
		return;
	n = read(fd, line, sizeof(line) - 1);
	close(fd);
	if (n <= 0)
		return;
	line[n] = '\0';
	line[strcspn(line, "\r\n")] = '\0';
	for (tok = strtok_r(line, " ", &save); tok;
	     tok = strtok_r(NULL, " ", &save)) {
		char *v = strchr(tok, '=');

		if (!v)
			continue;
		*v++ = '\0';
		if (!strcmp(tok, "state") && v[0] >= '0' && v[0] <= '2')
			blobmsg_add_string(&b, "conn_state",
					   states[v[0] - '0']);
		else if (!strcmp(tok, "connected"))
			blobmsg_add_u32(&b, "connected_count", atoi(v));
		else if (!strcmp(tok, "peer") && strcmp(v, "00:00:00:00:00:00"))
			blobmsg_add_string(&b, "peer", v);
		else if (!strcmp(tok, "name") && v[0])
			blobmsg_add_string(&b, "peer_name", v);
		else if (!strcmp(tok, "local_name") && v[0])
			blobmsg_add_string(&b, "name", v);
		else if (!strcmp(tok, "profile"))
			blobmsg_add_string(&b, "profile", v);
		else if (!strcmp(tok, "mtu"))
			blobmsg_add_u32(&b, "mtu", atoi(v));
		else if (!strcmp(tok, "rssi"))
			blobmsg_add_u32(&b, "rssi", atoi(v));
		else if (!strcmp(tok, "adv"))
			blobmsg_add_u8(&b, "adv", v[0] == '1');
	}
}

/* ---------- /dev/wq_ctl: CTRL passthrough ---------- */
static int ctl_fd = -1;

/* One synchronous CTRL exchange; body (optional) gets the REPLY body.
 * Returns the WQ result code, -1 on a transport failure (errno). */
static int wq_ctl(uint8_t cmd, const void *payload, uint8_t plen, void *body,
		  uint8_t *body_len)
{
	uint8_t req[1 + 32], rep[1 + 32];
	ssize_t n;
	int rc = -1;

	if (ctl_fd < 0)
		ctl_fd = open(WQ_CTL_DEV, O_RDWR | O_CLOEXEC);
	if (ctl_fd < 0)
		return -1;
	req[0] = cmd;
	memcpy(req + 1, payload, plen);
	if (write(ctl_fd, req, 1 + plen) < 0)
		return -1;
	n = read(ctl_fd, rep, sizeof(rep));
	if (n <= 0) {
		errno = EIO;
		return -1;
	}
	rc = rep[0];
	if (body && body_len) {
		uint8_t len = (uint8_t)(n - 1) < *body_len ? (uint8_t)(n - 1) : *body_len;

		memcpy(body, rep + 1, len);
		*body_len = len;
	}
	return rc;
}

/* WQ result code -> ubus status (transport failures: 502; no /dev/wq_ctl: 501) */
static int ctl_status(int rc)
{
	if (rc < 0)
		return errno == ENOENT ? UBUS_STATUS_NOT_SUPPORTED : UBUS_STATUS_CONNECTION_FAILED;
	switch (rc) {
	case WQ_OK:
		return 0;
	case WQ_ERR_PARAM:
		return UBUS_STATUS_INVALID_ARGUMENT;
	case WQ_ERR_NOT_SUPPORT:
		return UBUS_STATUS_NOT_SUPPORTED;
	case WQ_ERR_BUSY:
	case WQ_ERR_TIMEOUT:
	case WQ_ERR_STATE:
		return UBUS_STATUS_NO_DATA;       /* E_STATE 409 */
	default:
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
}

/* CAP_QUERY (30 B): the coprocessor's capability and state block */
struct cap_state {
	uint32_t fw, cap, heap_free, heap_min, fault, uptime_ms;
	uint8_t proto_major, proto_minor, enc_flags, enc_preset, audio_state, bt_flags;
};

/* the companion's BT address (OEM partition MAC): never changes, so one
 * round trip answers for good; NULL while the companion does not answer */
static const char *bt_mac(void)
{
	static char mac[18];
	static int have;
	uint8_t body[6];
	uint8_t len = sizeof(body);

	if (!have) {
		if (wq_ctl(WQ_CTRL_MAC_QUERY, NULL, 0, body, &len) != WQ_OK || len < 6)
			return NULL;
		snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
			 body[0], body[1], body[2], body[3], body[4], body[5]);
		have = 1;
	}
	return mac;
}

/* the companion chip's unique ID (CTRL 0x17, companion fw 2026120704+): 8 bytes
 * as the SoC gives them, 16 hex digits. The BLE name suffix (and the BT address
 * when no MAC was burned) are the last 4 of these bytes. Cached like the MAC;
 * NULL when the companion firmware does not answer the query */
const char *sysd_companion_chip_id(void)
{
	static char id[17];
	static int tried;
	uint8_t body[8];
	uint8_t len = sizeof(body);

	if (!tried) {
		tried = 1;
		if (wq_ctl(WQ_CTRL_CHIP_ID_QUERY, NULL, 0, body, &len) != WQ_OK || len < 8)
			return NULL;
		for (int i = 0; i < 8; i++)
			snprintf(id + i * 2, 3, "%02x", body[i]);
	}
	return id[0] ? id : NULL;
}

static int cap_query(struct cap_state *st)
{
	uint8_t body[30];
	uint8_t len = sizeof(body);
	int rc = wq_ctl(WQ_CTRL_CAP_QUERY, NULL, 0, body, &len);
	uint32_t v;

	if (rc != WQ_OK || len < 30)
		return rc == WQ_OK ? -1 : rc;
	st->proto_major = body[0];
	st->proto_minor = body[1];
#define U32(off) (body[off] | body[(off) + 1] << 8 | (uint32_t)body[(off) + 2] << 16 | (uint32_t)body[(off) + 3] << 24)
	st->fw = U32(2);
	st->cap = U32(6);
	st->heap_free = U32(10);
	st->heap_min = U32(14);
	st->fault = U32(18);
	st->uptime_ms = U32(22);
	st->enc_flags = body[26];
	st->enc_preset = body[27];
	st->audio_state = body[28];
	st->bt_flags = body[29];
	return 0;
}

/* versions.c: the firmware identity in one CAP_QUERY */
int sysd_companion_fw(unsigned *proto, unsigned *fw)
{
	struct cap_state cap;

	if (cap_query(&cap))
		return -1;
	*proto = cap.proto_major * 100 + cap.proto_minor;
	*fw = cap.fw;
	return 0;
}

#define BT_CTL_SET_BATTERY	7	/* arg: level 0..100; RAM on the WQ, 0 again after a reboot */
#define BT_CTL_GET_BATTERY	8	/* state = the level the BLE Battery Service reports */

/* BT_CTL {action, arg...}: reply {action, state}; the state byte comes back
 * as `state` (the WQ fills it per action: 1 = done / on). */
static int bt_ctl(uint8_t action, const void *arg, uint8_t arg_len, uint8_t *state)
{
	uint8_t pl[2 + BT_NAME_MAX];
	uint8_t body[2];
	uint8_t len = sizeof(body);
	int rc;

	pl[0] = action;
	pl[1] = arg_len;
	memcpy(pl + 2, arg, arg_len);
	rc = wq_ctl(WQ_CTRL_BT_CTL, pl, 2 + arg_len, body, &len);
	if (rc != WQ_OK)
		return rc;
	if (state)
		*state = len >= 2 ? body[1] : 0;
	return WQ_OK;
}

/* the state the WQ reports right after a request: the window block + the link
 * (so a page can render from the reply) */
static void add_state_full(void)
{
	int is_open, is_auto, window_s, remaining_s;

	if (pair_query(&is_open, &is_auto, &window_s, &remaining_s))
		return;
	add_state(is_open, is_auto, window_s, remaining_s);
	add_link_state();
}

/* bt.state: the same block as bt.status, pushed on every window
 * transition we cause or observe (open/close/clear/expiry), so pages
 * render from events instead of polling — each bt.status call is a WQ
 * round trip (docs/api/conventions.md 状态复制). Transitions the WQ
 * settles on its own (a pairing completing) still need a WQ push event. */
static void bt_state_publish(int is_open, int is_auto, int window_s,
			     int remaining_s)
{
	blob_buf_init(&evt_b, 0);
	blobmsg_add_u8(&evt_b, "open", is_open);
	blobmsg_add_u8(&evt_b, "auto", is_auto);
	blobmsg_add_u32(&evt_b, "window_s", window_s);
	blobmsg_add_u32(&evt_b, "remaining_s", remaining_s);
	ubus_send_event(ctx, "bt.state", evt_b.head);
	led_set_bt_pairing(is_open);
}

/* watcher: checks initial pairing state at boot and polls every 3 s ONLY
 * while the pairing window is open, so the white double-blink stops promptly
 * when a phone pairs, cancels or the window expires (zero traffic when closed). */
static void bt_watch_cb(struct uloop_timeout *t);
static struct uloop_timeout bt_watch_to = { .cb = bt_watch_cb };
static int bt_last_open = -1;
static int bt_init_tries;

static void bt_watch_cb(struct uloop_timeout *t)
{
	int is_open, is_auto, window_s, remaining_s;

	(void)t;
	if (pair_query(&is_open, &is_auto, &window_s, &remaining_s)) {
		if (bt_last_open < 0 && bt_init_tries < 5) {
			bt_init_tries++;
			uloop_timeout_set(&bt_watch_to, 3000);
		}
		return;
	}
	if (is_open != bt_last_open) {
		bt_last_open = is_open;
		bt_state_publish(is_open, is_auto, window_s, remaining_s);
	}
	if (is_open)
		uloop_timeout_set(&bt_watch_to, 3000);
}

/* emit + keep the pairing LED watcher in step with what the WQ just reported */
static void bt_observe(int is_open, int is_auto, int window_s, int remaining_s)
{
	bt_last_open = is_open;
	bt_state_publish(is_open, is_auto, window_s, remaining_s);
	uloop_timeout_cancel(&bt_watch_to);
	if (is_open)
		uloop_timeout_set(&bt_watch_to, 3000);
}

/* bt.status: {open, auto, window_s, remaining_s} */
static int bt_status(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	int is_open, is_auto, window_s, remaining_s;
	int ret = pair_query(&is_open, &is_auto, &window_s, &remaining_s);
	struct cap_state cap;

	if (ret)
		return ret;
	if (is_open != bt_last_open) {
		bt_last_open = is_open;
		led_set_bt_pairing(is_open);
		if (is_open)
			uloop_timeout_set(&bt_watch_to, 3000);
	}

	blob_buf_init(&b, 0);
	add_state(is_open, is_auto, window_s, remaining_s);
	add_link_state();
	{
		const char *mac = bt_mac();

		if (mac)
			blobmsg_add_string(&b, "mac", mac);
	}
	{
		const char *chip_id = sysd_companion_chip_id();

		if (chip_id)
			blobmsg_add_string(&b, "chip_id", chip_id);
	}
	/* companion: the coprocessor's own block (one more round trip; absent
	 * on a kernel without /dev/wq_ctl or when it does not answer) */
	{
		/* the BLE Battery Level the phone sees (default 0: no battery) */
		uint8_t level = 0;

		if (bt_ctl(BT_CTL_GET_BATTERY, NULL, 0, &level) == WQ_OK)
			blobmsg_add_u32(&b, "battery", level);
	}
	if (!cap_query(&cap)) {
		void *w = blobmsg_open_table(&b, "companion");

		blobmsg_add_u32(&b, "proto", cap.proto_major * 100 + cap.proto_minor);
		blobmsg_add_u32(&b, "fw", cap.fw);
		blobmsg_add_u32(&b, "cap", cap.cap);
		blobmsg_add_u32(&b, "heap_free_kb", cap.heap_free / 1024);
		blobmsg_add_u32(&b, "heap_min_kb", cap.heap_min / 1024);
		blobmsg_add_u32(&b, "fault_reason", cap.fault);
		blobmsg_add_double(&b, "uptime_s", (double)cap.uptime_ms / 1000.0);
		blobmsg_add_u32(&b, "enc_flags", cap.enc_flags);
		blobmsg_add_u32(&b, "enc_preset", cap.enc_preset);
		blobmsg_add_u8(&b, "playing", cap.audio_state & 1);
		blobmsg_add_u8(&b, "recording", (cap.audio_state >> 1) & 1);
		blobmsg_add_u8(&b, "call", (cap.audio_state >> 2) & 1);
		blobmsg_add_u8(&b, "connected", cap.bt_flags & 1);
		blobmsg_add_u8(&b, "advertising", (cap.bt_flags >> 1) & 1);
		blobmsg_add_u8(&b, "adv_off_by_user", (cap.bt_flags >> 2) & 1);
		blobmsg_close_table(&b, w);
	}
	return ubus_send_reply(c, req, b.head);
}

enum { ADV_ON, __ADV_MAX };
static const struct blobmsg_policy adv_policy[] = {
	[ADV_ON] = { .name = "on", .type = BLOBMSG_TYPE_BOOL },
};

/* bt.adv {on}: advertising on/off by the user (off is honoured by the WQ's
 * self-heal watchdog). The reply shows the link state afterwards. */
static int bt_adv(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg)
{
	struct blob_attr *tb[__ADV_MAX];
	uint8_t arg, state;
	int rc;

	blobmsg_parse(adv_policy, __ADV_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[ADV_ON] || blobmsg_type(tb[ADV_ON]) != BLOBMSG_TYPE_BOOL)
		return UBUS_STATUS_INVALID_ARGUMENT;
	arg = blobmsg_get_u8(tb[ADV_ON]) ? 1 : 0;
	rc = bt_ctl(1, &arg, 1, &state);
	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "adv", arg);
	add_state_full();
	return ubus_send_reply(c, req, b.head);
}

enum { VIS_MODE, __VIS_MAX };
static const struct blobmsg_policy vis_policy[] = {
	[VIS_MODE] = { .name = "mode", .type = BLOBMSG_TYPE_STRING },
};

/* bt.classic_visibility {mode: "off" | "connectable" | "discoverable"}: the
 * BR/EDR side (A2DP/HFP for phones); the BLE advertising is bt.adv. */
static int bt_classic_visibility(struct ubus_context *c, struct ubus_object *obj,
				 struct ubus_request_data *req, const char *method,
				 struct blob_attr *msg)
{
	struct blob_attr *tb[__VIS_MAX];
	static const char *modes[] = {"off", "connectable", "discoverable"};
	const char *m;
	uint8_t arg = 0xFF, state;
	int rc;

	blobmsg_parse(vis_policy, __VIS_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[VIS_MODE])
		return UBUS_STATUS_INVALID_ARGUMENT;
	m = blobmsg_get_string(tb[VIS_MODE]);
	for (uint8_t i = 0; i < 3; i++)
		if (!strcmp(m, modes[i]))
			arg = i;
	if (arg == 0xFF)
		return UBUS_STATUS_INVALID_ARGUMENT;
	rc = bt_ctl(5, &arg, 1, &state);
	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "mode", m);
	blobmsg_add_u32(&b, "state", state);
	return ubus_send_reply(c, req, b.head);
}

enum { NAME_TEXT, __NAME_MAX };
static const struct blobmsg_policy name_policy[] = {
	[NAME_TEXT] = { .name = "name", .type = BLOBMSG_TYPE_STRING },
};

/* bt.name.set {name}: 1..20 printable ASCII, kept on the coprocessor (KV) and
 * the advertising refreshed at once. */
static int bt_name_set(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__NAME_MAX];
	const char *n;
	size_t len;
	uint8_t state;
	int rc;

	blobmsg_parse(name_policy, __NAME_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[NAME_TEXT])
		return UBUS_STATUS_INVALID_ARGUMENT;
	n = blobmsg_get_string(tb[NAME_TEXT]);
	len = strlen(n);
	if (!len || len > BT_NAME_MAX)
		return UBUS_STATUS_INVALID_ARGUMENT;
	for (size_t i = 0; i < len; i++)
		if ((unsigned char)n[i] < 0x20 || (unsigned char)n[i] > 0x7e)
			return UBUS_STATUS_INVALID_ARGUMENT;
	rc = bt_ctl(4, n, (uint8_t)len, &state);
	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "name", n);
	blobmsg_add_u32(&b, "state", state);
	return ubus_send_reply(c, req, b.head);
}

/* bt.name.reset: back to the factory chip-UID name (reGoggles-xxxxxxxx) */
static int bt_name_reset(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	uint8_t state;
	int rc = bt_ctl(6, NULL, 0, &state);

	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	add_state_full();
	return ubus_send_reply(c, req, b.head);
}

enum { BAT_LEVEL, __BAT_MAX };
static const struct blobmsg_policy bat_policy[] = {
	[BAT_LEVEL] = { .name = "level", .type = BLOBMSG_TYPE_INT32 },
};

/* bt.battery.set {level}: what the BLE Battery Service reports to phones,
 * 0..100. The glasses have no battery, so it is 0 by default and goes back
 * to 0 at every coprocessor reboot (not stored). */
static int bt_battery_set(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__BAT_MAX];
	uint8_t level, state;
	int rc;

	blobmsg_parse(bat_policy, __BAT_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[BAT_LEVEL] || blobmsg_type(tb[BAT_LEVEL]) != BLOBMSG_TYPE_INT32)
		return UBUS_STATUS_INVALID_ARGUMENT;
	level = (uint8_t)blobmsg_get_u32(tb[BAT_LEVEL]);
	if ((int32_t)blobmsg_get_u32(tb[BAT_LEVEL]) < 0 || level > 100)
		return UBUS_STATUS_INVALID_ARGUMENT;
	rc = bt_ctl(BT_CTL_SET_BATTERY, &level, 1, &state);
	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "battery", state);
	return ubus_send_reply(c, req, b.head);
}

/* bt.battery.get: the level as the coprocessor reports it */
static int bt_battery_get(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	uint8_t level = 0;
	int rc = bt_ctl(BT_CTL_GET_BATTERY, NULL, 0, &level);

	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "battery", level);
	return ubus_send_reply(c, req, b.head);
}

enum { PAIR_WINDOW, __PAIR_MAX };
static const struct blobmsg_policy pair_policy[] = {
	[PAIR_WINDOW] = { .name = "window_s", .type = BLOBMSG_TYPE_INT32 },
};

/* bt.pairing.open {window_s?}: open (refresh) the window for window_s seconds
 * (default 120); 0 closes it. The reply is the state the WQ reports
 * right after the request. */
static int bt_pairing_open(struct ubus_context *c, struct ubus_object *obj,
		   struct ubus_request_data *req, const char *method,
		   struct blob_attr *msg)
{
	struct blob_attr *tb[__PAIR_MAX];
	char v[8];
	int is_open, is_auto, window_s, remaining_s;
	int ret, seconds = BT_WINDOW_DEFAULT_S;

	blobmsg_parse(pair_policy, __PAIR_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (tb[PAIR_WINDOW]) {
		seconds = (int32_t)blobmsg_get_u32(tb[PAIR_WINDOW]);
		if (seconds < 0 || seconds > BT_WINDOW_MAX_S)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	snprintf(v, sizeof(v), "%d", seconds);
	ret = pair_write(v);
	if (ret)
		return ret;
	ret = pair_query(&is_open, &is_auto, &window_s, &remaining_s);
	if (ret)
		return ret;
	blob_buf_init(&b, 0);
	add_state(is_open, is_auto, window_s, remaining_s);
	bt_observe(is_open, is_auto, window_s, remaining_s);
	return ubus_send_reply(c, req, b.head);
}

enum { UNPAIR_CONFIRM, __UNPAIR_MAX };
static const struct blobmsg_policy unpair_policy[] = {
	[UNPAIR_CONFIRM] = { .name = "confirm", .type = BLOBMSG_TYPE_BOOL },
};

/* bt.devices.forget {confirm?}: forget every paired device on the glasses (they
 * are disconnected; with no paired device left the window re-opens by
 * itself, which the WQ settles within ~2 s — the reply shows the state at
 * answer time). Without {confirm:true} only the plan comes back. */
static int bt_devices_forget(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	struct blob_attr *tb[__UNPAIR_MAX];
	int is_open, is_auto, window_s, remaining_s, tokens_revoked;
	int ret;

	blobmsg_parse(unpair_policy, __UNPAIR_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[UNPAIR_CONFIRM] || !blobmsg_get_u8(tb[UNPAIR_CONFIRM])) {
		blob_buf_init(&b, 0);
		blobmsg_add_string(&b, "what",
				   "forget every paired device and drop their links");
		blobmsg_add_u8(&b, "confirm_required", 1);
		return ubus_send_reply(c, req, b.head);
	}
	ret = pair_write("clear");
	if (ret)
		return ret;
	ret = pair_query(&is_open, &is_auto, &window_s, &remaining_s);
	if (ret)
		return ret;
	/* the pairing is the credential behind every paired-device token:
	 * none of them outlives the bonds */
	tokens_revoked = auth_paired_tokens_revoke();
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	add_state(is_open, is_auto, window_s, remaining_s);
	blobmsg_add_u32(&b, "tokens_revoked", tokens_revoked);
	bt_observe(is_open, is_auto, window_s, remaining_s);
	/* WQ settles auto-open ~2 s after bond clear; poll once to sync LED/state */
	uloop_timeout_set(&bt_watch_to, 2500);
	return ubus_send_reply(c, req, b.head);
}

/* Clear all user-persisted WQ state (BT name KV, ENC algo KV, ADV flag, bonds). */
void bt_companion_factory_reset(void)
{
	uint8_t algo_rst[4] = { 0x00, 0x00, 0xFF, 0x00 };
	uint8_t adv_on = 1;

	(void)bt_ctl(6, NULL, 0, NULL);
	(void)wq_ctl(WQ_CTRL_AUDIO_ALGO_PARAM_SET, algo_rst, sizeof(algo_rst),
		     NULL, NULL);
	(void)bt_ctl(1, &adv_on, 1, NULL);
	(void)pair_write("clear");
}

/* Trigger WQ SYS_RESET (0x01/0x05), which cold-reboots WQ and V881 together. */
int bt_companion_reset(void)
{
	char p[320];
	int fd;
	ssize_t n;

	pair_window_path(p, sizeof(p));
	if (!p[0])
		return -1;
	p[strlen(p) - strlen("bt_pair_window")] = '\0';
	strncat(p, "wq_reset", sizeof(p) - strlen(p) - 1);
	fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = write(fd, "1\n", 2);
	close(fd);
	return n == 2 ? 0 : -1;
}

static const struct ubus_method bt_methods[] = {
	UBUS_METHOD_NOARG("bt.status", bt_status),
	UBUS_METHOD("bt.pairing.open", bt_pairing_open, pair_policy),
	UBUS_METHOD("bt.devices.forget", bt_devices_forget, unpair_policy),
	UBUS_METHOD("bt.adv", bt_adv, adv_policy),
	UBUS_METHOD("bt.name.set", bt_name_set, name_policy),
	UBUS_METHOD_NOARG("bt.name.reset", bt_name_reset),
	UBUS_METHOD("bt.classic_visibility", bt_classic_visibility, vis_policy),
	UBUS_METHOD("bt.battery.set", bt_battery_set, bat_policy),
	UBUS_METHOD_NOARG("bt.battery.get", bt_battery_get),
};

static struct ubus_object_type bt_type =
	UBUS_OBJECT_TYPE("regoggles.bt", bt_methods);

static struct ubus_object bt_obj = {
	.name = "regoggles.bt",
	.type = &bt_type,
	.methods = bt_methods,
	.n_methods = ARRAY_SIZE(bt_methods),
};

int bt_register(struct ubus_context *c)
{
	int ret = ubus_add_object(c, &bt_obj);
	if (!ret)
		uloop_timeout_set(&bt_watch_to, 2000);
	return ret;
}
