/* streamcap.c — the height caps on streams started for clients that are
 * not on the USB cable (Wi-Fi, Bluetooth): sys.stream / sys.stream.set
 * {dual_max_h, single_max_h} — both cameras streaming, one camera
 * streaming. camerad applies them (camera.stream.start takes both and
 * caps a camera to the one in force); the gateway puts the values in for
 * such callers. 0 = no cap. /etc/regoggles/stream.conf holds changed
 * values; the defaults are 720 (both cameras) and 0 (one camera). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

#include "sysd.h"

#define STREAM_CONF "/etc/regoggles/stream.conf"
#define DUAL_DEF 720
#define SINGLE_DEF 0

static int dual_max_h = DUAL_DEF, single_max_h = SINGLE_DEF;
static int custom;
static struct blob_buf sb;

static int cap_valid(int v)
{
	return v == 0 || (v >= 240 && v <= 2160);
}

static void conf_read(void)
{
	char line[64];
	FILE *f = fopen(STREAM_CONF, "r");

	if (!f)
		return;
	custom = 1;
	while (fgets(line, sizeof(line), f)) {
		int v;

		if (sscanf(line, "dual %d", &v) == 1 && cap_valid(v))
			dual_max_h = v;
		else if (sscanf(line, "single %d", &v) == 1 && cap_valid(v))
			single_max_h = v;
	}
	fclose(f);
}

void streamcap_init(void)
{
	dual_max_h = DUAL_DEF;
	single_max_h = SINGLE_DEF;
	custom = 0;
	conf_read();
}

static void stream_reply(struct ubus_context *c, struct ubus_request_data *req,
			 int changed)
{
	blob_buf_init(&sb, 0);
	blobmsg_add_u32(&sb, "dual_max_h", dual_max_h);
	blobmsg_add_u32(&sb, "single_max_h", single_max_h);
	blobmsg_add_u8(&sb, "custom", custom);
	blobmsg_add_u8(&sb, "changed", changed);
	ubus_send_reply(c, req, sb.head);
}

int sysd_stream_get(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	stream_reply(c, req, 0);
	return 0;
}

enum { SC_DUAL, SC_SINGLE, __SC_MAX };
const struct blobmsg_policy stream_policy[__SC_MAX] = {
	[SC_DUAL]   = { .name = "dual_max_h", .type = BLOBMSG_TYPE_INT32 },
	[SC_SINGLE] = { .name = "single_max_h", .type = BLOBMSG_TYPE_INT32 },
};

/* sys.stream.set {dual_max_h?, single_max_h?}: 0 = no cap. Both at their
 * defaults removes the file; the file is the whole configuration */
int sysd_stream_set(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct blob_attr *tb[__SC_MAX] = { 0 };
	int d = dual_max_h, s = single_max_h;

	(void)obj; (void)method;
	blobmsg_parse(stream_policy, __SC_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[SC_DUAL] && !tb[SC_SINGLE])
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[SC_DUAL])
		d = (int)blobmsg_get_u32(tb[SC_DUAL]);
	if (tb[SC_SINGLE])
		s = (int)blobmsg_get_u32(tb[SC_SINGLE]);
	if (!cap_valid(d) || !cap_valid(s))
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (d == dual_max_h && s == single_max_h) {
		stream_reply(c, req, 0);
		return 0;
	}
	if (d == DUAL_DEF && s == SINGLE_DEF) {
		unlink(STREAM_CONF);
		custom = 0;
	} else {
		FILE *f = fopen(STREAM_CONF ".tmp", "w");

		if (!f)
			return UBUS_STATUS_UNKNOWN_ERROR;
		fprintf(f, "dual %d\nsingle %d\n", d, s);
		fclose(f);
		rename(STREAM_CONF ".tmp", STREAM_CONF);
		custom = 1;
	}
	dual_max_h = d;
	single_max_h = s;
	blob_buf_init(&evt_b, 0);
	blobmsg_add_u32(&evt_b, "dual_max_h", dual_max_h);
	blobmsg_add_u32(&evt_b, "single_max_h", single_max_h);
	ubus_send_event(ctx, "sys.stream", evt_b.head);
	stream_reply(c, req, 1);
	return 0;
}
