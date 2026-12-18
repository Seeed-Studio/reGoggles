/* usbmode.c — regoggles.system: sys.usb.mode.
 *
 * The USB port carries a CDC NCM network where the glasses are 192.168.9.1,
 * the hotspot's address, and the USB host gets 192.168.9.2 from udhcpd; adb
 * (FunctionFS) sits next to it by default and can be switched off — ep3 is an
 * interrupt endpoint on this SoC, so the five endpoints fit both
 * (patches/bsp/0032, 0033).
 *
 * adb is off while the marker /etc/regoggles/usb-noadb exists: a fresh unit
 * has none and a factory reset removes it, so adb is back on. Applying a
 * change is /etc/regoggles/usb-mode.sh, started detached: the switch
 * re-enumerates USB and may cut the very link the request came on, so the
 * reply goes first and the caller reconnects.
 *
 * The two addresses live in /etc/regoggles/usb-net.conf (IP= and HOST_IP=;
 * absent file = the defaults above, and a factory reset brings them back).
 * host_ip alone is optional: it defaults to the next address after ip.
 * Changing them re-runs the script. */
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

#include "sysd.h"

#define USB_NOADB_MARKER "/etc/regoggles/usb-noadb"
#define USB_MODE_SCRIPT "/etc/regoggles/usb-mode.sh"
#define USB_NET_CONF "/etc/regoggles/usb-net.conf"
#define USB_NET_DEFAULT_IP "192.168.9.1"
#define USB_NET_DEFAULT_HOST "192.168.9.2"

enum { UM_ADB, UM_IP, UM_HOST_IP, __UM_MAX };

const struct blobmsg_policy usbmode_policy[__UM_MAX] = {
	[UM_ADB] = { .name = "adb", .type = BLOBMSG_TYPE_BOOL },        /* absent = query */
	[UM_IP] = { .name = "ip", .type = BLOBMSG_TYPE_STRING },
	[UM_HOST_IP] = { .name = "host_ip", .type = BLOBMSG_TYPE_STRING },
};

static struct blob_buf b;

static int usb_adb_off(void)
{
	return access(USB_NOADB_MARKER, F_OK) == 0;
}

/* "a.b.c.d": four 0..255 fields and nothing else */
static int ipv4_ok(const char *s)
{
	struct in_addr a;
	unsigned v[4];

	return s && *s && inet_pton(AF_INET, s, &a) == 1 &&
	       sscanf(s, "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]) == 4;
}

/* the next address after ip (last field + 1); 0 when there is none */
static void next_address(const char *ip, char *out, size_t len)
{
	unsigned a, b, c, d;

	if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || d >= 255) {
		out[0] = '\0';
		return;
	}
	snprintf(out, len, "%u.%u.%u.%u", a, b, c, d + 1);
}

/* IP= and HOST_IP= from the conf; missing file or entry keeps the default */
static void usb_net_read(char *ip, size_t iplen, char *host, size_t hostlen)
{
	char line[128], def[32];
	FILE *f;

	snprintf(ip, iplen, "%s", USB_NET_DEFAULT_IP);
	snprintf(host, hostlen, "%s", USB_NET_DEFAULT_HOST);
	f = fopen(USB_NET_CONF, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strpbrk(line, "\r\n");

		if (nl)
			*nl = '\0';
		if (!strncmp(line, "IP=", 3) && ipv4_ok(line + 3))
			snprintf(ip, iplen, "%s", line + 3);
		else if (!strncmp(line, "HOST_IP=", 8) && ipv4_ok(line + 8))
			snprintf(host, hostlen, "%s", line + 8);
	}
	fclose(f);
	if (!strcmp(ip, host)) {
		next_address(ip, def, sizeof(def));
		if (def[0])
			snprintf(host, hostlen, "%s", def);
	}
}

static int usb_net_write(const char *ip, const char *host)
{
	char tmp[96];
	FILE *f;
	int fd;

	snprintf(tmp, sizeof(tmp), USB_NET_CONF ".tmp");
	fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		return -1;
	}
	fprintf(f, "IP=%s\nHOST_IP=%s\n", ip, host);
	fclose(f);
	return rename(tmp, USB_NET_CONF);
}

int sys_usb_mode(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg)
{
	struct blob_attr *tb[__UM_MAX], *cur;
	int rem;
	char ip[32], host[32], derived[32];
	int changed = 0, net_changed = 0, adb;

	/* blobmsg_parse drops an attribute of the wrong type silently; a wrongly
	 * typed argument is an error, not a query */
	blobmsg_for_each_attr(cur, msg, rem) {
		const char *n = blobmsg_name(cur);

		if (!strcmp(n, "adb") && blobmsg_type(cur) != BLOBMSG_TYPE_BOOL)
			return UBUS_STATUS_INVALID_ARGUMENT;
		if ((!strcmp(n, "ip") || !strcmp(n, "host_ip")) &&
		    blobmsg_type(cur) != BLOBMSG_TYPE_STRING)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	blobmsg_parse(usbmode_policy, __UM_MAX, tb, blob_data(msg), blob_len(msg));
	usb_net_read(ip, sizeof(ip), host, sizeof(host));
	if (tb[UM_IP] || tb[UM_HOST_IP]) {
		const char *nip = tb[UM_IP] ? blobmsg_get_string(tb[UM_IP]) : ip;
		const char *nh;

		next_address(nip, derived, sizeof(derived));
		nh = tb[UM_HOST_IP] ? blobmsg_get_string(tb[UM_HOST_IP]) : derived;
		if (!ipv4_ok(nip) || !ipv4_ok(nh) || !strcmp(nip, nh))
			return UBUS_STATUS_INVALID_ARGUMENT;
		if (strcmp(nip, ip) || strcmp(nh, host)) {
			if (usb_net_write(nip, nh) != 0)
				return UBUS_STATUS_UNKNOWN_ERROR;
			snprintf(ip, sizeof(ip), "%s", nip);
			snprintf(host, sizeof(host), "%s", nh);
			net_changed = 1;
		}
	}
	if (tb[UM_ADB]) {
		int want = blobmsg_get_bool(tb[UM_ADB]);

		if (!want && !usb_adb_off()) {
			int fd = open(USB_NOADB_MARKER, O_CREAT | O_WRONLY, 0644);

			if (fd < 0)
				return UBUS_STATUS_UNKNOWN_ERROR;
			close(fd);
			changed = 1;
		} else if (want && usb_adb_off()) {
			if (unlink(USB_NOADB_MARKER) != 0)
				return UBUS_STATUS_UNKNOWN_ERROR;
			changed = 1;
		}
	}
	adb = !usb_adb_off();
	if (changed || net_changed)
		system("(sh " USB_MODE_SCRIPT " >/tmp/usb-mode.log 2>&1 </dev/null &)");
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "adb", adb);
	blobmsg_add_u8(&b, "changed", changed);
	/* the glasses' address on usb0 and the one the USB host gets */
	blobmsg_add_string(&b, "ip", ip);
	blobmsg_add_string(&b, "host_ip", host);
	return ubus_send_reply(c, req, b.head);
}
