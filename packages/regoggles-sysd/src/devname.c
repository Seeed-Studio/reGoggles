/* devname.c — the device name (regoggles.system): the mDNS instance name
 * and the hostname follow it. /etc/regoggles/device.name holds the custom
 * name (factory reset removes it); without it the name is
 * reGoggles-<first 8 characters of the serial>. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

#include "sysd.h"

#define NAME_FILE "/etc/regoggles/device.name"
#define NAME_MAX 63             /* the hostname limit */

static char cur[NAME_MAX + 1];  /* the effective name */
static int custom;              /* 1: from NAME_FILE */
static struct blob_buf nb;

static int name_valid(const char *s)
{
	size_t n = strlen(s);

	if (!n || n > NAME_MAX)
		return 0;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-'))
			return 0;
	}
	return s[0] != '-' && s[n - 1] != '-';
}

static void default_name(char *out, size_t len)
{
	char serial[64];

	sysd_device_serial(serial, sizeof(serial));
	if (serial[0])
		snprintf(out, len, "reGoggles-%.8s", serial);
	else
		snprintf(out, len, "regoggles");
}

static void apply_hostname(void)
{
	sethostname(cur, strlen(cur));
}

void devname_init(void)
{
	char v[NAME_MAX + 2];

	sysd_read_line(NAME_FILE, v, sizeof(v), "");
	v[strcspn(v, "\r\n")] = '\0';
	if (name_valid(v)) {
		snprintf(cur, sizeof(cur), "%s", v);
		custom = 1;
	} else {
		default_name(cur, sizeof(cur));
		custom = 0;
	}
	apply_hostname();
}

const char *sysd_device_name(void)
{
	return cur;
}

static void name_reply(struct ubus_context *c, struct ubus_request_data *req,
		       int changed)
{
	char h[NAME_MAX + 1];

	blob_buf_init(&nb, 0);
	blobmsg_add_string(&nb, "name", cur);
	blobmsg_add_u8(&nb, "custom", custom);
	if (gethostname(h, sizeof(h)) == 0)
		blobmsg_add_string(&nb, "hostname", h);
	blobmsg_add_u8(&nb, "changed", changed);
	ubus_send_reply(c, req, nb.head);
}

int sysd_name_get(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	name_reply(c, req, 0);
	return 0;
}

enum { DN_NAME, __DN_MAX };
const struct blobmsg_policy devname_policy[__DN_MAX] = {
	[DN_NAME] = { .name = "name", .type = BLOBMSG_TYPE_STRING },
};

/* sys.name.set {name}: "" is back to the default */
int sysd_name_set(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg)
{
	struct blob_attr *tb[__DN_MAX] = { 0 };

	(void)obj; (void)method;
	blobmsg_parse(devname_policy, __DN_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[DN_NAME])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *n = blobmsg_get_string(tb[DN_NAME]);
	if (*n && !name_valid(n))
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (!*n ? !custom : !strcmp(n, cur)) {
		name_reply(c, req, 0);    /* already that name */
		return 0;
	}

	if (!*n) {
		unlink(NAME_FILE);
		default_name(cur, sizeof(cur));
		custom = 0;
	} else {
		FILE *f = fopen(NAME_FILE ".tmp", "w");

		if (!f)
			return UBUS_STATUS_UNKNOWN_ERROR;
		fprintf(f, "%s\n", n);
		fclose(f);
		rename(NAME_FILE ".tmp", NAME_FILE);
		snprintf(cur, sizeof(cur), "%s", n);
		custom = 1;
	}
	apply_hostname();
	mdns_announce();
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "name", cur);
	ubus_send_event(ctx, "sys.name", evt_b.head);
	name_reply(c, req, 1);
	return 0;
}
