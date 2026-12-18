/* sysd — reGoggles V881 system service.
 * Registers ubus objects regoggles.system and regoggles.network.wifi
 * (contract: docs/api/objects/system.md). This file: platform queries, config
 * store, reboot/poweroff, registration. wifi.c owns the wifi object and
 * the net.* poll; health.c owns the ok/warn/crit machine and its
 * events. sys.config persists to tmpfs only (volatile) until a writable
 * data partition exists.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <dirent.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>
#include <time.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <linux/reboot.h>
#include <glob.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <errno.h>
#include <libubox/uloop.h>
#include <regoggles_version.h>

#include "sysd.h"
#include "auth.h"

#define CONFIG_STORE "/var/regoggles/config"
#define NTP_CONF "/etc/regoggles/ntp.conf"
#define NTPD_BIN (getenv("SYSD_NTPD_CMD") ? getenv("SYSD_NTPD_CMD") : "/usr/sbin/ntpd")

/* clock anchor state (see clock_anchor_load) — declared early because
 * sys.info reports boot_seq / clock_valid */
static long long anchor_epoch_ms;
static long long anchor_uptime_ms;
static long anchor_boot_seq;
static int anchor_valid;
static void clock_anchor_save_force_seq(void);
static const char *const NTP_FALLBACK[] = {
	"ntp.aliyun.com", "pool.ntp.org", "time.nist.gov",
};

struct ubus_context *ctx;
static struct blob_buf b;
struct blob_buf evt_b;

enum { CONFIG_KEY, CONFIG_VAL, __CONFIG_MAX };
static const struct blobmsg_policy config_policy[] = {
	[CONFIG_KEY] = { .name = "key", .type = BLOBMSG_TYPE_STRING },
	[CONFIG_VAL] = { .name = "val", .type = BLOBMSG_TYPE_STRING },
};

enum { REBOOT_MODE, __REBOOT_MAX };
static const struct blobmsg_policy reboot_policy[] = {
	[REBOOT_MODE] = { .name = "mode", .type = BLOBMSG_TYPE_STRING },
};

/* LED methods live in led.c */

enum { SSH_ENABLED, __SSH_MAX };
static const struct blobmsg_policy ssh_policy[] = {
	[SSH_ENABLED] = { .name = "enabled", .type = BLOBMSG_TYPE_BOOL },  /* absent = query */
};

enum { TIMESET_EPOCH, __TIMESET_MAX };
/* policy type 0 = any type: the wire packs JSON ints fitting u32 as INT32
 * (libubox json convention), so a 1970-era epoch_ms arrives INT32 while a
 * real wall-clock one arrives INT64. Both are accepted; read width-aware. */
static const struct blobmsg_policy timeset_policy[] = {
	[TIMESET_EPOCH] = { .name = "epoch_ms", .type = 0 },
};

/* Read the first line of `path` into `out` (NUL-terminated, trimmed);
 * fall back to `fallback` when unreadable. */
void sysd_read_line(const char *path, char *out, size_t len,
		      const char *fallback)
{
	out[0] = '\0';
	FILE *f = fopen(path, "r");
	if (f) {
		if (fgets(out, len, f)) {
			out[strcspn(out, "\r\n")] = '\0';
		} else {
			out[0] = '\0';
		}
		fclose(f);
	}
	if (!out[0])
		snprintf(out, len, "%s", fallback);
}

/* Pull KEY='VALUE' out of an openwrt_release-style file. */
static void release_key(const char *path, const char *key,
			char *out, size_t len, const char *fallback)
{
	out[0] = '\0';
	FILE *f = fopen(path, "r");
	if (f) {
		char line[256], want[64];
		snprintf(want, sizeof(want), "%s='", key);
		size_t wl = strlen(want);
		while (fgets(line, sizeof(line), f)) {
			if (strncmp(line, want, wl))
				continue;
			snprintf(out, len, "%s", line + wl);
			char *q = strchr(out, '\'');
			if (q)
				*q = '\0';
			break;
		}
		fclose(f);
	}
	if (!out[0])
		snprintf(out, len, "%s", fallback);
}

/* Pull KEY=value (unquoted, env-file style — /etc/regoggles_version) out of
 * `path`. */
void env_key(const char *path, const char *key,
	     char *out, size_t len, const char *fallback)
{
	out[0] = '\0';
	FILE *f = fopen(path, "r");
	if (f) {
		char line[256], want[64];
		snprintf(want, sizeof(want), "%s=", key);
		size_t wl = strlen(want);
		while (fgets(line, sizeof(line), f)) {
			if (strncmp(line, want, wl))
				continue;
			snprintf(out, len, "%s", line + wl);
			out[strcspn(out, "\r\n")] = '\0';
			break;
		}
		fclose(f);
	}
	if (!out[0])
		snprintf(out, len, "%s", fallback);
}

/* Run `cmd`, capture stdout (first len-1 bytes), hard-kill the process
 * group after timeout_s. Returns exit status, -2 on timeout. Same shape
 * as otad's run_timed — a hung child must not wedge the daemon. */
int sysd_run_cmd(const char *cmd, char *out, size_t len, int timeout_s)
{
	if (out && len)
		out[0] = '\0';
	int fds[2];
	if (pipe(fds))
		return -1;
	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]); close(fds[1]);
		return -1;
	}
	if (pid == 0) {
		setsid();
		close(fds[0]);
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		close(fds[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	size_t got = 0;
	if (out)
		fcntl(fds[0], F_SETFL, O_NONBLOCK);
	time_t deadline = time(NULL) + timeout_s;
	for (;;) {
		if (out) {
			ssize_t n = read(fds[0], out + got, len - 1 - got);
			if (n > 0) {
				got += n;
				out[got] = '\0';
			}
		}
		int status;
		pid_t r = waitpid(pid, &status, WNOHANG);
		if (r == pid) {
			close(fds[0]);
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		}
		if (r < 0 && errno == ECHILD) {
			/* uloop's waitpid(-1) reaped it: the exit status is gone,
			 * what it printed is the result */
			close(fds[0]);
			return got > 0 ? 0 : -1;
		}
		if (time(NULL) > deadline) {
			kill(-pid, SIGKILL);
			waitpid(pid, &status, 0);
			close(fds[0]);
			return -2;
		}
		usleep(50 * 1000);
	}
}

/* Active A/B slot from the U-Boot boot_partition variable ("A"/"B"). */
const char *active_slot(void)
{
	FILE *p = popen("fw_printenv -n boot_partition 2>/dev/null", "r");
	static char slot[8] = "A";
	if (p) {
		char v[64] = "";
		if (fgets(v, sizeof(v), p)) {
			v[strcspn(v, "\r\n")] = '\0';
			if (strstr(v, "bootB"))
				snprintf(slot, sizeof(slot), "B");
			else if (strstr(v, "bootA"))
				snprintf(slot, sizeof(slot), "A");
		}
		pclose(p);
	}
	return slot;
}

/* First thermal zone whose type contains `needle`, in degrees C;
 * 0 when absent (single-digit centigrade readings are implausible for
 * these SoCs, so 0 reads as "no sensor"). */
int sysd_zone_temp_ex(const char *needle, int *found)
{
	char p[128], t[64];
	*found = 0;
	for (int i = 0; i < 8; i++) {
		snprintf(p, sizeof(p),
			 "/sys/class/thermal/thermal_zone%d/type", i);
		sysd_read_line(p, t, sizeof(t), "");
		if (!t[0] || !strstr(t, needle))
			continue;
		snprintf(p, sizeof(p),
			 "/sys/class/thermal/thermal_zone%d/temp", i);
		sysd_read_line(p, t, sizeof(t), "0");
		*found = 1;
		return atoi(t) / 1000;
	}
	return 0;
}

int sysd_zone_temp(const char *needle)
{
	int found;
	return sysd_zone_temp_ex(needle, &found);
}

static int sysd_info(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	char buf[128];
	long uptime_s = 0;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "model", "reGoggles");

	sysd_device_serial(buf, sizeof(buf));
	blobmsg_add_string(&b, "serial", buf);

	/* Version block: the build-time /etc/regoggles_version carries the
	 * repo identity (git tag-hash-date, SDK fingerprint); the OpenWrt
	 * release stays as the distro baseline. */
	env_key("/etc/regoggles_version", "REGOOGLES_VERSION", buf,
		sizeof(buf), "unknown");
	blobmsg_add_string(&b, "fw_version", buf);
	env_key("/etc/regoggles_version", "REGOOGLES_GIT_HASH", buf,
		sizeof(buf), "");
	if (buf[0])
		blobmsg_add_string(&b, "git_hash", buf);
	env_key("/etc/regoggles_version", "REGOOGLES_GIT_BRANCH", buf,
		sizeof(buf), "");
	if (buf[0])
		blobmsg_add_string(&b, "git_branch", buf);
	env_key("/etc/regoggles_version", "REGOOGLES_BUILD_DATE", buf,
		sizeof(buf), "");
	if (buf[0])
		blobmsg_add_string(&b, "build_date", buf);
	env_key("/etc/regoggles_version", "SDK_VERSION", buf,
		sizeof(buf), "");
	if (buf[0])
		blobmsg_add_string(&b, "sdk_version", buf);
	release_key("/etc/openwrt_release", "DISTRIB_RELEASE", buf,
		    sizeof(buf), "unknown");
	blobmsg_add_string(&b, "distro_version", buf);

	blobmsg_add_string(&b, "slot", active_slot());
	blobmsg_add_string(&b, "wifi_state", sysd_wifi_state());

	FILE *f = fopen("/proc/uptime", "r");
	if (f) {
		double up = 0;
		if (fscanf(f, "%lf", &up) == 1)
			uptime_s = (long)up;
		fclose(f);
	}
	blobmsg_add_u32(&b, "uptime_s", (uint32_t)uptime_s);
	blobmsg_add_u32(&b, "boot_seq", (uint32_t)anchor_boot_seq);
	blobmsg_add_u8(&b, "clock_valid", anchor_valid);

	/* the anchor, sampled back to back: every ts_ns a reply or a file
	 * carries is CLOCK_BOOTTIME; wall = epoch_ms + (ts_ns - boottime_ns) */
	struct timespec boot, now;
	clock_gettime(CLOCK_BOOTTIME, &boot);
	if (!clock_gettime(CLOCK_REALTIME, &now) && now.tv_sec > 0) {
		void *an = blobmsg_open_table(&b, "anchor");
		blobmsg_add_u64(&b, "boottime_ns",
				(uint64_t)boot.tv_sec * 1000000000ull + boot.tv_nsec);
		blobmsg_add_u64(&b, "epoch_ms",
				(uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
		blobmsg_close_table(&b, an);
		blobmsg_add_u64(&b, "epoch_ms",
				(uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
		char iso[32];
		sysd_time_iso(iso, sizeof(iso));
		blobmsg_add_string(&b, "time_iso", iso);
	}
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int sysd_temp(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	/* a zone the board does not have is left out, not reported as 0 °C */
	int found;
	int t = sysd_zone_temp_ex("cpu", &found);
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "unit", "C");
	if (found)
		blobmsg_add_u32(&b, "cpu", t);
	t = sysd_zone_temp_ex("cam", &found);
	if (found)
		blobmsg_add_u32(&b, "cam", t);
	t = sysd_zone_temp_ex("wq", &found);
	if (found)
		blobmsg_add_u32(&b, "wq", t);

	/* what health.c warns on (health.conf may have moved it) */
	void *th = blobmsg_open_table(&b, "thresholds");
	blobmsg_add_u32(&b, "warn", sysd_health_warn_c());
	blobmsg_add_u32(&b, "crit", sysd_health_crit_c());
	blobmsg_close_table(&b, th);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* Set-only key/val store (per the IDL — no getter is defined). Volatile
 * by design: /var is tmpfs until a writable data partition exists. */
static int sysd_config(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__CONFIG_MAX];

	blobmsg_parse(config_policy, __CONFIG_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[CONFIG_KEY] || !tb[CONFIG_VAL])
		return UBUS_STATUS_INVALID_ARGUMENT;

	const char *key = blobmsg_get_string(tb[CONFIG_KEY]);
	const char *val = blobmsg_get_string(tb[CONFIG_VAL]);
	if (!key[0] || strchr(key, '=') || strpbrk(key, " \t\n"))
		return UBUS_STATUS_INVALID_ARGUMENT;

	char tmp[192];
	snprintf(tmp, sizeof(tmp), "%s.tmp", CONFIG_STORE);
	FILE *in = fopen(CONFIG_STORE, "r");
	FILE *out = fopen(tmp, "w");
	if (!out)
		return UBUS_STATUS_UNKNOWN_ERROR;

	char line[256], want[192];
	snprintf(want, sizeof(want), "%s=", key);
	size_t wl = strlen(want);
	int replaced = 0;
	if (in) {
		while (fgets(line, sizeof(line), in)) {
			if (!strncmp(line, want, wl)) {
				fprintf(out, "%s=%s\n", key, val);
				replaced = 1;
			} else {
				fputs(line, out);
			}
		}
		fclose(in);
	}
	if (!replaced)
		fprintf(out, "%s=%s\n", key, val);
	fclose(out);
	if (rename(tmp, CONFIG_STORE))
		return UBUS_STATUS_UNKNOWN_ERROR;
	return 0;
}

static struct uloop_timeout reboot_timer;
static int reboot_efex_mode;
static struct uloop_timeout poweroff_timer;
static void poweroff_fire(struct uloop_timeout *t);
static const char *poweroff_reason = "api";
static int poweroff_temp;            /* the thermal policy's reading */

/* sys.poweroff, the power key and the thermal policy all leave through
 * here: reason goes out as an event, the thermal one is kept for the
 * next boot (thermal.c reads it back). */
void sysd_poweroff_schedule(const char *reason, int delay_ms, int temp_c)
{
	poweroff_reason = reason;
	poweroff_temp = temp_c;
	poweroff_timer.cb = poweroff_fire;
	uloop_timeout_set(&poweroff_timer, delay_ms);
}

void sysd_poweroff_cancel(void)
{
	uloop_timeout_cancel(&poweroff_timer);
}

static void notify_wq_poweroff(void)
{
	glob_t g;
	if (glob("/sys/bus/serial/drivers/wq7036/*/wq_poweroff", 0, NULL, &g) != 0)
		return;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		int fd = open(g.gl_pathv[i], O_WRONLY | O_CLOEXEC);
		if (fd >= 0) {
			ssize_t _r = write(fd, "1\n", 2);
			(void)_r;
			close(fd);
			break;
		}
	}
	globfree(&g);
}

static void poweroff_fire(struct uloop_timeout *t)
{
	(void)t;
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "reason", poweroff_reason);
	if (poweroff_temp)
		blobmsg_add_u32(&evt_b, "temp_c", poweroff_temp);
	ubus_send_event(ctx, "sys.poweroff", evt_b.head);
	if (poweroff_temp)
		thermal_shutdown_record(poweroff_temp);
	led_set_shutdown();
	notify_wq_poweroff();
	if (system("/sbin/poweroff") != 0) {
		sync();
		reboot(RB_POWER_OFF);
	}
}

static void write_rtc_efex_flag(void)
{
	glob_t g;
	if (glob("/sys/devices/platform/soc*/*rtc*/flag", 0, NULL, &g) != 0)
		return;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		int fd = open(g.gl_pathv[i], O_WRONLY | O_CLOEXEC);
		if (fd >= 0) {
			ssize_t _r = write(fd, "efex\n", 5);
			(void)_r;
			close(fd);
			break;
		}
	}
	globfree(&g);
}

static void reboot_fire(struct uloop_timeout *t)
{
	(void)t;
	sync();
	if (reboot_efex_mode) {
		write_rtc_efex_flag();
		syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
			LINUX_REBOOT_CMD_RESTART2, "efex");
	}
	reboot(RB_AUTOBOOT);
}

static int sysd_reboot(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__REBOOT_MAX];

	blobmsg_parse(reboot_policy, __REBOOT_MAX, tb, blob_data(msg),
		      blob_len(msg));
	const char *mode = tb[REBOOT_MODE] ?
		blobmsg_get_string(tb[REBOOT_MODE]) : "normal";
	if (strcmp(mode, "normal") && strcmp(mode, "efex"))
		return UBUS_STATUS_NOT_SUPPORTED;

	reboot_efex_mode = (strcmp(mode, "efex") == 0);
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "mode", mode);
	ubus_send_reply(c, req, b.head);

	reboot_timer.cb = reboot_fire;
	uloop_timeout_set(&reboot_timer, 300);
	return 0;
}

static int sysd_poweroff(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	(void)obj;
	(void)method;
	(void)msg;
	blob_buf_init(&b, 0);
	ubus_send_reply(c, req, b.head);
	sysd_poweroff_schedule("api", 300, 0);
	return 0;
}

/* ── factory reset ────────────────────────────────────────────────
 * User data off the device; firmware and calibration stay, the root
 * account goes back to the image default password (changed again at
 * next login). The root file system goes back to the image too: the
 * boot loader environment's parts_clean makes /init format the overlay
 * partition (rootfs_data) before mounting it, so every change to the
 * root file system — installed packages, edited files — is discarded.
 * Without {confirm:true} the method only returns the plan. The erase
 * runs in a forked child (gigabytes of rm must not sit in this loop);
 * the outcome is an event (sys.factory.reset stage=done), then the
 * reboot. Admin-only (ADMIN_ONLY in auth.c). */
struct reset_item {
	const char *path;   /* fixed shell glob, rm -rf'd by the child */
	const char *what;
	int wifi;           /* spared under keep_wifi */
};
#define RESET_WIFI 1
static const struct reset_item reset_items[] = {
	{ "/mnt/UDISK/recordings/*", "recordings", 0 },
	{ "/mnt/UDISK/audio/*", "audio recordings", 0 },
	{ "/mnt/UDISK/regoggles-upload-*.swu", "staged firmware images", 0 },
	{ "/mnt/UDISK/media-pipeline.log", "logs", 0 },
	{ "/mnt/UDISK/boot-dmesg.txt", "logs", 0 },
	{ "/mnt/UDISK/jpegtest.jpg*", "debug leftovers", 0 },
	{ "/mnt/UDISK/regoggles-clock", "clock anchor", 0 },
	{ "/mnt/UDISK/regoggles-boots.log", "boot log", 0 },
	{ "/mnt/UDISK/regoggles-thermal.log", "thermal log", 0 },
	{ "/mnt/UDISK/regoggles-wqota", "WQ OTA result", 0 },
	{ "/etc/regoggles/thermal.conf", "thermal policy thresholds and limits (the defaults come back)", 0 },
	{ "/etc/regoggles/audio.conf", "audio volume (the defaults come back)", 0 },
	{ "/etc/regoggles/led.conf", "indicator brightness config (the defaults come back)", 0 },
	{ "/etc/regoggles/camera-led.conf", "camera white LED preference (the default comes back)", 0 },
	{ "/mnt/UDISK/.password-set", "changed-password marker (the default password comes back)", 0 },
	{ "/etc/regoggles/devices.conf", "discovery ledger", 0 },
	{ "/etc/regoggles/ssh.off", "SSH-off setting", 0 },
	{ "/etc/regoggles/usb-noadb", "USB ADB off setting (adb comes back on next to the NCM network)", 0 },
	{ "/etc/regoggles/usb-net.conf", "USB network addresses (the default 192.168.9.1 comes back)", 0 },
	{ "/etc/dropbear/authorized_keys", "SSH keys added by API", 0 },
	{ "/etc/regogglesd/ptokens", "paired-device (Bluetooth) tokens", 0 },
	{ "/mnt/UDISK/regoggles-wifi.conf", "saved Wi-Fi networks", RESET_WIFI },
	{ "/etc/regoggles/wifi.conf", "saved Wi-Fi networks", RESET_WIFI },
	{ "/calib/wifi.conf", "saved Wi-Fi networks", RESET_WIFI },
};

enum { RESET_CONFIRM, RESET_KEEP_WIFI, RESET_REBOOT, __RESET_MAX };
static const struct blobmsg_policy reset_policy[] = {
	[RESET_CONFIRM] = { .name = "confirm", .type = BLOBMSG_TYPE_BOOL },
	[RESET_KEEP_WIFI] = { .name = "keep_wifi", .type = BLOBMSG_TYPE_BOOL },
	[RESET_REBOOT] = { .name = "reboot", .type = BLOBMSG_TYPE_BOOL },
};

static int reset_running;
static int reset_wants_reboot = 1;
static struct uloop_process reset_proc;
static struct uloop_timeout reset_reboot_to;

static void reset_stage(const char *stage)
{
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "stage", stage);
	ubus_send_event(ctx, "sys.factory.reset", evt_b.head);
}

static void reset_reboot_cb(struct uloop_timeout *t)
{
	(void)t;
	sync();
	if (bt_companion_reset() == 0)
		sleep(2);
	reboot(RB_AUTOBOOT);
}

static void reset_done_cb(struct uloop_process *p, int ret)
{
	(void)p;
	reset_running = 0;
	fprintf(stderr, "sysd: factory reset: erase done (%d)%s\n", ret,
		WIFEXITED(ret) && WEXITSTATUS(ret) == 3 ?
		" — parts_clean NOT set: the overlay will not be formatted" : "");
	reset_stage("done");
	bt_companion_factory_reset();
	if (reset_wants_reboot)
		uloop_timeout_set(&reset_reboot_to, 2000);
	else
		led_set_factory_reset(0);
}

static int reset_fork(int keep_wifi)
{
	/* the account goes back to the image default (auth.password.restore
	 * logic in shell form: this runs in the child, after the rm) */
	char cmd[1024] = "rm -rf";
	size_t used = strlen(cmd);

	for (size_t i = 0; i < ARRAY_SIZE(reset_items); i++) {
		if (keep_wifi && reset_items[i].wifi)
			continue;
		int w = snprintf(cmd + used, sizeof(cmd) - used, " %s",
				 reset_items[i].path);
		if (w < 0 || (size_t)w >= sizeof(cmd) - used)
			return -1;
		used += w;
	}
	/* parts_clean rootfs_data: /init zeroes and reformats the overlay
	 * partition before mounting it at the next boot (Tina's own
	 * mechanism, UDISK is not touched) */
	int w = snprintf(cmd + used, sizeof(cmd) - used,
			 "; cp /etc/regoggles/default-shadow /etc/shadow"
			 " && chmod 600 /etc/shadow"
			 "; fw_setenv parts_clean rootfs_data || exit 3"
			 "; mkdir -p /mnt/UDISK/recordings /mnt/UDISK/audio"
			 "; exec true");
	if (w < 0 || (size_t)w >= sizeof(cmd) - used)
		return -1;
	pid_t pid = fork();
	if (pid == 0) {
		freopen("/dev/null", "w", stderr);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	if (pid < 0)
		return -1;
	reset_proc.pid = pid;
	reset_proc.cb = reset_done_cb;
	uloop_process_add(&reset_proc);
	return 0;
}

/* sys.factory.reset {confirm?, keep_wifi?, reboot?} */
static int sysd_factory_reset(struct ubus_context *c, struct ubus_object *obj,
			      struct ubus_request_data *req,
			      const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__RESET_MAX];

	blobmsg_parse(reset_policy, __RESET_MAX, tb, blob_data(msg),
		      blob_len(msg));
	int keep_wifi = tb[RESET_KEEP_WIFI] &&
			blobmsg_get_u8(tb[RESET_KEEP_WIFI]);
	int reboot_after = !tb[RESET_REBOOT] ||
			   blobmsg_get_u8(tb[RESET_REBOOT]);

	if (!tb[RESET_CONFIRM] || !blobmsg_get_u8(tb[RESET_CONFIRM])) {
		/* the plan only — nothing is touched without confirm */
		blob_buf_init(&b, 0);
		void *arr = blobmsg_open_array(&b, "erase");
		for (size_t i = 0; i < ARRAY_SIZE(reset_items); i++) {
			if (keep_wifi && reset_items[i].wifi)
				continue;
			void *t = blobmsg_open_table(&b, "");
			blobmsg_add_string(&b, "what", reset_items[i].what);
			blobmsg_add_string(&b, "path", reset_items[i].path);
			blobmsg_close_table(&b, t);
		}
		blobmsg_close_array(&b, arr);
		blobmsg_add_u8(&b, "keep_wifi", keep_wifi);
		blobmsg_add_string(&b, "overlay", "the overlay partition is formatted at the next boot: every change to the root file system (installed packages, edited files) is discarded");
		blobmsg_add_string(&b, "keeps", "firmware, calibration, hotspot config");
		blobmsg_add_string(&b, "companion", "companion Bluetooth bonds, custom BT name and audio algo config are cleared and the companion cold-reboots");
		blobmsg_add_string(&b, "account", "root goes back to the image's default password; it must be changed again at next login");
		return ubus_send_reply(c, req, b.head);
	}
	if (reset_running)
		return UBUS_STATUS_NO_DATA;
	if (reset_fork(keep_wifi))
		return UBUS_STATUS_UNKNOWN_ERROR;
	reset_running = 1;
	reset_wants_reboot = reboot_after;
	reset_reboot_to.cb = reset_reboot_cb;
	led_set_factory_reset(1);
	fprintf(stderr, "sysd: factory reset: erasing%s\n",
		keep_wifi ? " (keeping Wi-Fi)" : "");
	reset_stage("erasing");

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	blobmsg_add_u8(&b, "keep_wifi", keep_wifi);
	blobmsg_add_u8(&b, "reboot", reboot_after);
	return ubus_send_reply(c, req, b.head);
}

/* Wall-clock as "YYYY-MM-DD HH:MM:SS" UTC (no tz database on board). */
/* ── clock anchor: wall time that survives a batteryless reboot ──────
 * This board has no RTC, so every boot starts at 1970. The anchor file
 * on UDISK pairs a wall-clock epoch with the monotonic uptime it was
 * taken at; at boot we project epoch + (uptime_now − anchor_uptime).
 * The error is the time spent off (seconds), not days. boot_seq is a
 * monotonic counter bumped every boot so recordings can be ORDERED
 * correctly even when the wall clock was never set. */
#define CLOCK_ANCHOR "/mnt/UDISK/regoggles-clock"
static long long uptime_ms_now(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	if (!f)
		return -1;
	double up = 0;
	if (fscanf(f, "%lf", &up) != 1)
		up = -1;
	fclose(f);
	return up < 0 ? -1 : (long long)(up * 1000.0);
}

long sysd_uptime_s(void)
{
	return uptime_ms_now() / 1000;
}

/* write-through: epoch_ms/uptime_ms/boot_seq, atomically */
static void clock_anchor_save(void)
{
	if (getenv("SYSD_SETTIME_DISABLE"))
		return;
	long long up = uptime_ms_now();
	if (up < 0)
		return;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	if (ts.tv_sec < 1000000000LL)   /* pre-2001: clock not set, keep old */
		return;
	anchor_epoch_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
	anchor_uptime_ms = up;
	char tmp[128];
	snprintf(tmp, sizeof(tmp), "%s.tmp", CLOCK_ANCHOR);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "epoch_ms %lld\nuptime_ms %lld\nboot_seq %ld\n",
		anchor_epoch_ms, anchor_uptime_ms, anchor_boot_seq);
	fclose(f);
	rename(tmp, CLOCK_ANCHOR);
	anchor_valid = 1;
}

/* boot history on UDISK (bounded, ~200 boots); 0 = clock never synced */
static void boot_log_append(long long epoch_ms)
{
	const char *path = "/mnt/UDISK/regoggles-boots.log";
	struct stat st;

	if (getenv("SYSD_SETTIME_DISABLE"))
		return;
	if (stat(path, &st) == 0 && st.st_size > 4096)
		truncate(path, 0);
	FILE *f = fopen(path, "a");
	if (!f)
		return;
	fprintf(f, "%lld boot_seq=%ld\n", epoch_ms, anchor_boot_seq);
	fclose(f);
}

/* boot: restore the clock, bump boot_seq. A daemon restart is not a boot:
 * the running clock and boot_seq stay. Returns 1 when the clock is valid. */
static int clock_anchor_load(void)
{
	FILE *f = fopen(CLOCK_ANCHOR, "r");
	if (f) {
		char k[32]; long long v;
		while (fscanf(f, "%31s %lld", k, &v) == 2) {
			if (!strcmp(k, "epoch_ms")) anchor_epoch_ms = v;
			else if (!strcmp(k, "uptime_ms")) anchor_uptime_ms = v;
			else if (!strcmp(k, "boot_seq")) anchor_boot_seq = v;
		}
		fclose(f);
	}
	long long up = uptime_ms_now();
	if (up < 0)
		return 0;
	anchor_valid = anchor_epoch_ms > 1000000000000LL &&
		       anchor_uptime_ms > 0;
	if (sysd_uptime_s() > 120)
		return anchor_valid;
	anchor_boot_seq++;
	if (!anchor_valid) {
		/* never synced: still persist the bumped boot_seq for ordering */
		clock_anchor_save_force_seq();
		boot_log_append(0);
		return 0;
	}
	long long now_ms = anchor_epoch_ms + (up - anchor_uptime_ms);
	if (now_ms < anchor_epoch_ms)
		now_ms = anchor_epoch_ms;   /* uptime reset below anchor: clamp */
	struct timeval tv = { .tv_sec = now_ms / 1000,
			      .tv_usec = (now_ms % 1000) * 1000 };
	if (!getenv("SYSD_SETTIME_DISABLE"))
		settimeofday(&tv, NULL);
	fprintf(stderr, "sysd: clock restored from anchor: +%lld s since "
		"last save, boot_seq=%ld\n",
		(long long)(up - anchor_uptime_ms) / 1000, anchor_boot_seq);
	anchor_uptime_ms = up;
	clock_anchor_save();
	boot_log_append(now_ms);
	return 1;
}

/* boot_seq must advance even with no wall clock — write the seq alone */
static void clock_anchor_save_force_seq(void)
{
	char tmp[128];
	snprintf(tmp, sizeof(tmp), "%s.tmp", CLOCK_ANCHOR);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "epoch_ms %lld\nuptime_ms %lld\nboot_seq %ld\n",
		anchor_epoch_ms, anchor_uptime_ms, anchor_boot_seq);
	fclose(f);
	rename(tmp, CLOCK_ANCHOR);
}

/* refresh the anchor periodically so the off-time error stays bounded */
static struct uloop_timeout anchor_to;
static void anchor_tick(struct uloop_timeout *t)
{
	uloop_timeout_set(t, 600 * 1000);
	clock_anchor_save();
}

long sysd_boot_seq(void) { return anchor_boot_seq; }
int sysd_clock_valid(void) { return anchor_valid; }

void sysd_time_iso(char *out, size_t len)
{
	time_t t = time(NULL);
	struct tm tm;
	gmtime_r(&t, &tm);
	strftime(out, len, "%Y-%m-%dT%H:%M:%SZ", &tm);   /* UTC, ISO 8601 */
}

/* The device's serial: the one provisioned in the device tree when there
 * is one, else the SoC's own factory serial (the first 16 hex digits of
 * sunxi_serial — unique per chip, survives reflashing). "unknown" only
 * when neither exists. The mDNS instance name and sys.info share it. */
void sysd_device_serial(char *out, size_t len)
{
	sysd_read_line("/proc/device-tree/serial-number", out, len, "");
	for (char *p = out; *p; p++)
		if (!isalnum((unsigned char)*p)) {   /* alphanumerics only */
			*p = '\0';
			break;
		}
	if (out[0])
		return;
	FILE *f = fopen("/sys/class/sunxi_info/sys_info", "r");
	if (f) {
		char line[256];
		while (fgets(line, sizeof(line), f)) {
			char *s = strstr(line, "sunxi_serial");
			if (!s)
				continue;
			s += strlen("sunxi_serial");
			while (*s == ' ' || *s == ':' || *s == '\t')
				s++;
			size_t j = 0;
			for (; *s && j < len - 1 && j < 16 && isxdigit((unsigned char)*s); s++)
				out[j++] = *s;
			out[j] = '\0';
			break;
		}
		fclose(f);
	}
	if (!out[0])
		snprintf(out, len, "unknown");
}

/* Append "-p <server>" for every non-empty line of NTP_CONF (one server
 * per line); fall back to the compiled list. Returns the command length. */
static int ntpd_servers(char *cmd, size_t len)
{
	size_t used = 0;
	FILE *f = fopen(NTP_CONF, "r");
	if (f) {
		char line[128];
		while (fgets(line, sizeof(line), f) && used + 64 < len) {
			line[strcspn(line, "\r\n# ")] = '\0';
			if (line[0])
				used += snprintf(cmd + used, len - used,
						 " -p %s", line);
		}
		fclose(f);
	}
	if (!used) {
		for (size_t i = 0; i < sizeof(NTP_FALLBACK) / sizeof(NTP_FALLBACK[0]); i++)
			used += snprintf(cmd + used, len - used,
					 " -p %s", NTP_FALLBACK[i]);
	}
	return used;
}

/* sys.time.set: two paths, one contract (docs/api/objects/system.md).
 * {epoch_ms} applies the caller's clock directly (browser time sync —
 * works with no upstream); without args it fires a one-shot background
 * `ntpd -q` against the configured servers (networked case; the boot
 * S46ntpd daemon keeps time continuously). Detached on purpose: sysd's
 * uloop must not block on a network sync that can take seconds.
 * Hang-safety (the swupdate_cmd.sh lesson): `timeout` bounds the one-shot
 * — busybox ntpd -q never exits on its own when servers are unreachable —
 * and a re-entry guard answers E_BUSY while one is still in flight. */
static time_t timeset_inflight_until;

static int sysd_time_set(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__TIMESET_MAX];
	blobmsg_parse(timeset_policy, __TIMESET_MAX, tb, blob_data(msg),
		      blob_len(msg));

	blob_buf_init(&b, 0);
	if (tb[TIMESET_EPOCH]) {
		uint64_t ms;
		int vtype = blobmsg_type(tb[TIMESET_EPOCH]);
		if (vtype == BLOBMSG_TYPE_INT64)
			ms = blobmsg_get_u64(tb[TIMESET_EPOCH]);
		else if (vtype == BLOBMSG_TYPE_INT32)
			ms = blobmsg_get_u32(tb[TIMESET_EPOCH]);
		else
			return UBUS_STATUS_INVALID_ARGUMENT;
		/* a garbage value here corrupts the system clock and the
		 * RTC; reject anything before 2001-09-09 */
		if (ms < 1000000000000ULL)
			return UBUS_STATUS_INVALID_ARGUMENT;
		struct timeval tv = {
			.tv_sec = ms / 1000,
			.tv_usec = (ms % 1000) * 1000,
		};
		/* host tests run unprivileged — env hook skips the syscall */
		int rc = getenv("SYSD_SETTIME_DISABLE") ? 0 : settimeofday(&tv, NULL);
		if (rc)
			return UBUS_STATUS_PERMISSION_DENIED;
		clock_anchor_save();   /* no RTC: UDISK anchor is what survives */
		/* Sync the RTC hardware too: wake alarms compare against the RTC
		 * counter, which starts at garbage on this batteryless board —
		 * with only the system clock set, every wakealarm lands that
		 * much (hundreds..thousands of s) in the RTC's future (bench
		 * 2026-09-15: 30s alarm -> 97min sleep). hwclock -w is one
		 * ioctl; same env gate as settimeofday for host tests. */
		int rtc_ok = -1;
		if (!getenv("SYSD_SETTIME_DISABLE"))
			rtc_ok = system("/sbin/hwclock -w >/dev/null 2>&1");
		blobmsg_add_string(&b, "applied", "manual");
		blobmsg_add_u8(&b, "rtc_synced", rtc_ok == 0);
	} else {
		time_t now = time(NULL);
		if (timeset_inflight_until && now < timeset_inflight_until)
			return UBUS_STATUS_INVALID_ARGUMENT; /* E_BUSY convention (otad) */
		timeset_inflight_until = now + 65;   /* timeout 60 + slack */
		char cmd[512];
		int used = snprintf(cmd, sizeof(cmd),
				    "timeout 60 %s -q -N", NTPD_BIN);
		used += ntpd_servers(cmd + used, sizeof(cmd) - used);
		/* RTC follows a successful NTP sync for the same wakealarm-domain
		 * reason as the manual path (see above). */
		used += snprintf(cmd + used, sizeof(cmd) - used,
				 " && /sbin/hwclock -w");
		snprintf(cmd + used, sizeof(cmd) - used,
			 " >/dev/null 2>&1 &");
		if (system(cmd))
			return UBUS_STATUS_UNKNOWN_ERROR;
		blobmsg_add_string(&b, "applied", "ntpd");
		blobmsg_add_u8(&b, "async", true);
	}
	uint64_t epoch_ms = 0;
	struct timespec now;
	if (!clock_gettime(CLOCK_REALTIME, &now) && now.tv_sec > 0)
		epoch_ms = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
	blobmsg_add_u64(&b, "epoch_ms", epoch_ms);
	char iso[32];
	sysd_time_iso(iso, sizeof(iso));
	blobmsg_add_string(&b, "time_iso", iso);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* sys.ssh: {enabled:bool} toggles the S49sshd gate (marker + start/stop);
 * without args reports the live state. Password auth is the shared
 * /etc/shadow store; keys are managed by regoggles.auth auth.keys.*. */
static int sysd_ssh(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct blob_attr *tb[__SSH_MAX];
	blobmsg_parse(ssh_policy, __SSH_MAX, tb, blob_data(msg), blob_len(msg));

	char pid[64];
	int running = sysd_run_cmd("pidof dropbear", pid, sizeof(pid), 5) == 0
		      && pid[0];

	if (tb[SSH_ENABLED]) {
		int want = blobmsg_get_u8(tb[SSH_ENABLED]);
		if (want) {
			unlink("/etc/regoggles/ssh.off");
			system("/etc/init.d/S49sshd start >/dev/null 2>&1");
			/* a missing host key is generated aside: the server follows */
			for (int i = 0; i < 10 && !running; i++) {
				usleep(300 * 1000);
				running = sysd_run_cmd("pidof dropbear", pid,
						       sizeof(pid), 5) == 0 && pid[0];
			}
		} else {
			int fd = open("/etc/regoggles/ssh.off",
				      O_CREAT | O_WRONLY, 0644);
			if (fd >= 0)
				close(fd);
			system("/etc/init.d/S49sshd stop >/dev/null 2>&1");
			running = 0;
		}
	}
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "enabled", running);
	blobmsg_add_u8(&b, "enabled_at_boot",
		       access("/etc/regoggles/ssh.off", F_OK) != 0);
	return ubus_send_reply(c, req, b.head);
}

/* ── regoggles.discovery: peer reGoggles devices on the LAN ──────
 * LIVE list: one-shot mDNS browse (_regoggles._tcp.local) via the mdns
 * package's regoggles-mdns-browse tool; pipe format
 * "instance|ip|port|model|fw|slot" per line; --iface matches wifi.c's
 * WLAN_IFACE. KNOWN list: persisted ledger /etc/regoggles/devices.conf
 * (phone-wifi semantics — a successful browse auto-saves/updates the
 * device, first_seen/last_seen in epoch seconds). Live entries carry
 * known=true/false; known entries carry last_seen. */
#define DEV_STORE "/etc/regoggles/devices.conf"
#define DEV_MAX 32

struct dev_row {
	char instance[80];
	char ip[40];
	int port;
	char model[40];
	char fw[40];
	char slot[16];
	long first_seen, last_seen;
};

static int dev_load(struct dev_row *rows, int max)
{
	int n = 0;
	FILE *f = fopen(DEV_STORE, "r");
	if (!f)
		return 0;
	char line[512];
	while (n < max && fgets(line, sizeof(line), f)) {
		struct dev_row *d = &rows[n];
		/* 8 |-separated fields, EMPTY allowed (model/fw/slot) —
		 * sscanf %[..] collapses them, walk the separators */
		char *fl[8];
		int fi = 1;
		fl[0] = line;
		for (char *c = line; *c && fi < 8; c++)
			if (*c == '|') {
				*c = '\0';
				fl[fi++] = c + 1;
			}
		if (fi != 8)
			continue;
		fl[7][strcspn(fl[7], "\r\n")] = '\0';
		snprintf(d->instance, sizeof(d->instance), "%s", fl[0]);
		snprintf(d->ip, sizeof(d->ip), "%s", fl[1]);
		d->port = atoi(fl[2]);
		snprintf(d->model, sizeof(d->model), "%s", fl[3]);
		snprintf(d->fw, sizeof(d->fw), "%s", fl[4]);
		snprintf(d->slot, sizeof(d->slot), "%s", fl[5]);
		d->first_seen = atol(fl[6]);
		d->last_seen = atol(fl[7]);
		n++;
	}
	fclose(f);
	return n;
}

static int dev_save(const struct dev_row *rows, int n)
{
	char tmp[192];
	snprintf(tmp, sizeof(tmp), "%s.tmp", DEV_STORE);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return -1;
	for (int i = 0; i < n; i++)
		fprintf(f, "%s|%s|%d|%s|%s|%s|%ld|%ld\n",
			rows[i].instance, rows[i].ip, rows[i].port,
			rows[i].model, rows[i].fw, rows[i].slot,
			rows[i].first_seen, rows[i].last_seen);
	fclose(f);
	return rename(tmp, DEV_STORE);
}

static void dev_row_out(const struct dev_row *d, int known_flag)
{
	void *t = blobmsg_open_table(&b, "");
	blobmsg_add_string(&b, "instance", d->instance);
	blobmsg_add_string(&b, "ip", d->ip);
	blobmsg_add_u32(&b, "port", (uint32_t)d->port);
	blobmsg_add_string(&b, "model", d->model);
	blobmsg_add_string(&b, "fw", d->fw);
	blobmsg_add_string(&b, "slot", d->slot);
	blobmsg_add_u64(&b, "first_seen_ms", (uint64_t)d->first_seen * 1000);
	blobmsg_add_u64(&b, "last_seen_ms", (uint64_t)d->last_seen * 1000);
	if (known_flag >= 0)
		blobmsg_add_u8(&b, "known", known_flag);
	blobmsg_close_table(&b, t);
}

/* The browse takes ~3 s (mdns.c): it runs in a forked child so sysd's
 * loop — and with it every auth.check — stays responsive; the reply is
 * deferred until the child exits (same pattern as the Wi-Fi scan). */
#define DISC_FILE "/tmp/.regoggles_discovery"

static struct ubus_request_data disc_req;
static int disc_pending;
static struct uloop_process disc_proc;

static void discovery_answer(struct ubus_request_data *req,
			     const struct browse_row *found, int nfound)
{
	struct dev_row known[DEV_MAX];
	int nknown = dev_load(known, DEV_MAX);

	/* live rows from the browse; auto-save into the ledger (phone
	 * semantics) */
	struct dev_row live[DEV_MAX];
	int nlive = 0, save = 0;
	for (int bi = 0; bi < nfound && nlive < DEV_MAX; bi++) {
		struct dev_row d = {0};
		if (!found[bi].ip[0] || !found[bi].port)
			continue;   /* unresolved instance */
		snprintf(d.instance, sizeof(d.instance), "%s",
			 found[bi].instance);
		snprintf(d.ip, sizeof(d.ip), "%s", found[bi].ip);
		d.port = found[bi].port;
		snprintf(d.model, sizeof(d.model), "%s", found[bi].model);
		snprintf(d.fw, sizeof(d.fw), "%s", found[bi].fw);
		snprintf(d.slot, sizeof(d.slot), "%s", found[bi].slot);
		int idx = -1;
		for (int i = 0; i < nknown; i++)
			if (!strcmp(known[i].instance, d.instance)) {
				idx = i;
				break;
			}
		time_t now = time(NULL);
		if (idx >= 0) {   /* update the ledger row in place */
			snprintf(known[idx].ip, sizeof(known[idx].ip), "%s", d.ip);
			known[idx].port = d.port;
			snprintf(known[idx].fw, sizeof(known[idx].fw), "%s", d.fw);
			snprintf(known[idx].slot, sizeof(known[idx].slot), "%s", d.slot);
			known[idx].last_seen = now;
			d.first_seen = known[idx].first_seen;
			d.last_seen = now;
		} else if (nknown < DEV_MAX) {
			known[nknown] = d;
			known[nknown].first_seen = now;
			known[nknown].last_seen = now;
			d.first_seen = now;
			d.last_seen = now;
			nknown++;
		}
		save = 1;
		live[nlive++] = d;
	}
	if (save)
		dev_save(known, nknown);

	int n = 0;
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "devices");
	for (int i = 0; i < nlive; i++) {
		int is_known = 0;
		for (int k = 0; k < nknown; k++)
			if (!strcmp(known[k].instance, live[i].instance))
				is_known = 1;
		dev_row_out(&live[i], is_known);
		n++;
	}
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "count", n);
	ubus_send_reply(ctx, req, b.head);
	ubus_complete_deferred_request(ctx, req, 0);
}

static void disc_done_cb(struct uloop_process *p, int ret)
{
	disc_proc.pid = 0;
	if (!disc_pending)
		return;
	disc_pending = 0;
	struct browse_row found[DEV_MAX];
	int nfound = 0;
	FILE *f = fopen(DISC_FILE, "r");
	if (f) {
		char line[640];
		while (nfound < DEV_MAX && fgets(line, sizeof(line), f)) {
			struct browse_row *r = &found[nfound];
			if (sscanf(line, "%79[^|]|%15[^|]|%d|%39[^|]|%39[^|]|%15[^\n]\n",
				   r->instance, r->ip, &r->port, r->model, r->fw,
				   r->slot) == 6)
				nfound++;
		}
		fclose(f);
	}
	unlink(DISC_FILE);
	discovery_answer(&disc_req, found, nfound);
}

static int discovery_live(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	if (disc_pending)
		return UBUS_STATUS_NO_DATA;   /* one browse at a time (409) */
	unlink(DISC_FILE);
	pid_t pid = fork();
	if (pid == 0) {
		struct browse_row rows[DEV_MAX];
		int n = mdns_browse("wlan0", 3, rows, DEV_MAX);
		FILE *f = fopen(DISC_FILE, "w");
		if (f) {
			for (int i = 0; i < n; i++)
				fprintf(f, "%s|%s|%d|%s|%s|%s\n", rows[i].instance,
					rows[i].ip, rows[i].port, rows[i].model,
					rows[i].fw, rows[i].slot);
			fclose(f);
		}
		_exit(0);
	}
	if (pid < 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	ubus_defer_request(c, req, &disc_req);
	disc_pending = 1;
	disc_proc.pid = pid;
	disc_proc.cb = disc_done_cb;
	uloop_process_add(&disc_proc);
	return 0;   /* deferred — the reply comes from disc_done_cb */
}

static int discovery_known(struct ubus_context *c, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct dev_row known[DEV_MAX];
	int n = dev_load(known, DEV_MAX);

	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "devices");
	for (int i = 0; i < n; i++)
		dev_row_out(&known[i], -1);
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "count", n);
	return ubus_send_reply(c, req, b.head);
}

enum { FORGET_INSTANCE, __FORGET_MAX };
static const struct blobmsg_policy forget_policy[] = {
	[FORGET_INSTANCE] = { .name = "instance", .type = BLOBMSG_TYPE_STRING },
};

static int discovery_forget(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__FORGET_MAX];
	blobmsg_parse(forget_policy, __FORGET_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[FORGET_INSTANCE])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *inst = blobmsg_get_string(tb[FORGET_INSTANCE]);

	struct dev_row known[DEV_MAX];
	int n = dev_load(known, DEV_MAX);
	int idx = -1;
	for (int i = 0; i < n; i++)
		if (!strcmp(known[i].instance, inst)) {
			idx = i;
			break;
		}
	if (idx < 0)
		return UBUS_STATUS_NOT_FOUND;
	memmove(known + idx, known + idx + 1,
		(n - idx - 1) * sizeof(*known));
	if (dev_save(known, n - 1))
		return UBUS_STATUS_UNKNOWN_ERROR;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "forgot", inst);
	blobmsg_add_u32(&b, "total", n - 1);
	return ubus_send_reply(c, req, b.head);
}

/* ── peripheral presence ─────────────────────────────────────── */

static int fexists(const char *fmt, ...)
{
	char p[192];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(p, sizeof(p), fmt, ap);
	va_end(ap);
	return access(p, F_OK) == 0;
}

/* SC1220 seat probe: read the chip ID register over i2c-dev. Boot-time
 * binding proves nothing for the camera-2 seat — its PY32 forward bus
 * often settles after the module loader's detect pass, so the driver
 * stays unbound on a seated module. The ID read answers NOW. */
static int sc1220_seated(int bus)
{
	char dev[16];
	unsigned char reg[2] = {0x31, 0x07};
	unsigned char id = 0;
	int fd, n;

	snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
	fd = open(dev, O_RDWR);
	if (fd < 0)
		return 0;
	if (ioctl(fd, I2C_SLAVE, 0x10) < 0) {
		close(fd);
		return 0;
	}
	if (write(fd, reg, 2) != 2) {
		close(fd);
		return 0;
	}
	n = read(fd, &id, 1);
	close(fd);
	return n == 1 && id == 0xd5;
}

/* an i2c driver dir only contains bound devices (e.g. "1-0052") beyond
 * its own attrs — driver presence alone proves nothing */
static int i2c_driver_bound(const char *drv)
{
	char p[160];
	DIR *d;
	struct dirent *ent;
	int bound = 0;

	snprintf(p, sizeof(p), "/sys/bus/i2c/drivers/%s", drv);
	d = opendir(p);
	if (!d)
		return 0;
	while ((ent = readdir(d))) {
		if (ent->d_name[0] >= '0' && ent->d_name[0] <= '9') {
			bound = 1;
			break;
		}
	}
	closedir(d);
	return bound;
}

static int sysd_peripherals(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req,
			    const char *method, struct blob_attr *msg)
{
	/* Every entry: id (stable, the API's own name for it), name (what it
	 * is, English), type, present; hardware detail follows per type. */
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "peripherals");
	/* the extension slots (one live companion query): what sits on them
	 * is present only while the slot has power */
	unsigned st[2], fl[2];
	int samd;
	modules_cached(st, fl);
	/* the IO extension module takes the ToF's connector (slot 2): seated,
	 * the slot is powered but there is no ToF on it */
	samd = i2c_driver_bound("samd21-bridge");

	/* cameras: read the SC1220 chip ID (0x3107 = 0xd5) directly —
	 * binding state is boot-luck on the camera-2 fwd bus, the ID read
	 * answers whether the module is actually seated */
	{
		const char *ids[] = { "camera-0", "camera-1" };
		const char *cams[] = { "built-in camera", "external camera module" };
		const int buses[] = { 1, 3 };
		const char *drvs[] = { "sc1220iot_mipi", "sc1220iot_mipi_2" };
		for (int i = 0; i < 2; i++) {
			void *t = blobmsg_open_table(&b, "");
			blobmsg_add_string(&b, "id", ids[i]);
			blobmsg_add_string(&b, "name", cams[i]);
			blobmsg_add_string(&b, "type", "camera");
			/* bound = detected at boot; the raw ID read covers the
			 * re-seated-after-boot case (a bound addr reads EBUSY
			 * through i2c-dev, so both signals are needed). The
			 * external module's sensor client stays bound across a
			 * slot power cut: unpowered = absent */
			blobmsg_add_u8(&b, "present",
				       i == 1 ? (st[0] == 2 && modules_cam1_registered()) :
				       (i2c_driver_bound(drvs[i]) ||
					sc1220_seated(buses[i])));
			blobmsg_close_table(&b, t);
		}
	}
	/* IMUs: iio lsm6dsv devices, with DEN/INT state */
	{
		const char *ids[] = { "imu-0", "imu-1" };
		const char *imus[] = { "IMU on the body", "IMU on the camera module" };
		for (int i = 0; i < 2; i++) {
			char base[96], name[32] = "", id[16];
			FILE *f;
			void *t = blobmsg_open_table(&b, "");
			snprintf(id, sizeof(id), "imu-%d", i);

			snprintf(base, sizeof(base),
				 "/sys/bus/iio/devices/iio:device%d", i);
			{
				char p[224];
				FILE *nf;
				snprintf(p, sizeof(p), "%s/name", base);
				nf = fopen(p, "r");
				if (nf) {
					if (fgets(name, sizeof(name), nf)) {
						name[strcspn(name, "\r\n")] = 0;
					}
					fclose(nf);
				}
			}
			blobmsg_add_string(&b, "id", id);
			blobmsg_add_string(&b, "name", imus[i]);
			blobmsg_add_string(&b, "type", "imu");
			if (name[0])
				blobmsg_add_string(&b, "model", name);
			blobmsg_add_u8(&b, "present", name[0] != 0);
			if (name[0]) {
				char p[224];
				int v = 0;
				snprintf(p, sizeof(p), "%s/den_enable", base);
				f = fopen(p, "r");
				if (f) { if (fscanf(f, "%d", &v) == 1) blobmsg_add_u8(&b, "den", v); fclose(f); }
				v = 0;
				snprintf(p, sizeof(p), "%s/int_enable", base);
				f = fopen(p, "r");
				if (f) { if (fscanf(f, "%d", &v) == 1) blobmsg_add_u8(&b, "int_en", v); fclose(f); }
			}
			blobmsg_close_table(&b, t);
		}
	}
	/* WQ7036 companion (keys/BT/OTA pipes) */
	{
		void *t = blobmsg_open_table(&b, "");
		int bt = fexists("/dev/wq_bt");
		int ota = fexists("/dev/wq_ota");
		blobmsg_add_string(&b, "id", "wq");
		blobmsg_add_string(&b, "name", "companion chip (keys, Bluetooth, audio codec, power)");
		blobmsg_add_string(&b, "type", "companion");
		blobmsg_add_string(&b, "model", "WQ7036");
		blobmsg_add_u8(&b, "present", bt && ota);
		if (bt) blobmsg_add_u8(&b, "bt", 1);
		if (ota) blobmsg_add_u8(&b, "ota", 1);
		/* fw = the driver's SYS_VERSION build stamp ("20261125T142521Z");
		 * the driver caches it at link-up, so this read never wakes the
		 * WQ link */
		{
			DIR *d = opendir("/sys/bus/serial/drivers/wq7036");
			struct dirent *ent;

			while (d && (ent = readdir(d))) {
				char p[320], line[64];
				FILE *f;
				if (ent->d_name[0] == '.')
					continue;
				snprintf(p, sizeof(p),
					 "/sys/bus/serial/drivers/wq7036/%s/fw_version",
					 ent->d_name);
				f = fopen(p, "r");
				if (!f)
					continue;
				if (fgets(line, sizeof(line), f)) {
					line[strcspn(line, "\r\n")] = 0;
					if (line[0] && strcmp(line, "unknown"))
						blobmsg_add_string(&b, "fw", line);
				}
				fclose(f);
				break;
			}
			if (d)
				closedir(d);
		}
		blobmsg_close_table(&b, t);
	}
	/* The two extension slots are fixed-purpose (1 = camera module / IO,
	 * 2 = ToF) and have their own surface — sys.modules, sys.module.power,
	 * sys.module.N events — so they are not repeated here as peripherals. */
	/* WiFi */
	{
		void *t = blobmsg_open_table(&b, "");
		int w = fexists("/sys/class/net/wlan0");
		char state[24] = "";
		FILE *f = fopen("/sys/class/net/wlan0/operstate", "r");

		if (f) { if (fgets(state, sizeof(state), f)) state[strcspn(state, "\r\n")] = 0; fclose(f); }
		blobmsg_add_string(&b, "id", "wifi");
		blobmsg_add_string(&b, "name", "Wi-Fi");
		blobmsg_add_string(&b, "type", "wifi");
		blobmsg_add_string(&b, "model", "AIC8800");
		blobmsg_add_u8(&b, "present", w);
		if (state[0]) blobmsg_add_string(&b, "state", state);
		blobmsg_close_table(&b, t);
	}
	/* I2C bridges */
	{
		void *t = blobmsg_open_table(&b, "");
		int py32 = fexists("/sys/bus/i2c/devices/i2c-3");
		blobmsg_add_string(&b, "id", "py32");
		blobmsg_add_string(&b, "name", "I2C bridge to the camera module");
		blobmsg_add_string(&b, "type", "bridge");
		blobmsg_add_string(&b, "model", "PY32");
		blobmsg_add_u8(&b, "present", py32);
		/* firmware from the bridge driver (fw 0x50+; absent on older ones) */
		{
			FILE *pf = fopen("/sys/bus/i2c/devices/1-0011/fw_state", "r");
			char line[256], ver[16] = "";

			if (pf && fgets(line, sizeof line, pf) &&
			    sscanf(line, "version=%15s", ver) == 1) {
				const char *p = strstr(line, "active=");

				const char *chip_id = sysd_py32_chip_id();

				blobmsg_add_string(&b, "fw", ver);
				if (chip_id)
					blobmsg_add_string(&b, "chip_id", chip_id);
				if (p && p[7])
					blobmsg_add_string(&b, "slot", (char[]){p[7], 0});
				blobmsg_add_u8(&b, "boot", strstr(line, "boot=1") != NULL);
				blobmsg_add_u8(&b, "trial", strstr(line, "trial=1") != NULL);
			}
			if (pf)
				fclose(pf);
		}
		blobmsg_close_table(&b, t);
		t = blobmsg_open_table(&b, "");
		blobmsg_add_string(&b, "id", "samd21");
		blobmsg_add_string(&b, "name", "IO expander");
		blobmsg_add_string(&b, "type", "bridge");
		blobmsg_add_string(&b, "model", "SAMD21");
		blobmsg_add_u8(&b, "present", samd);
		/* fw = the bridge driver's cached version/build_id (probe-time
		 * read; a driver rebind after a module OTA refreshes it) */
		if (samd) {
			char ver[32] = "", bid[32] = "";
			FILE *f = fopen("/sys/bus/i2c/devices/1-0021/version", "r");
			if (f) { if (fgets(ver, sizeof(ver), f)) ver[strcspn(ver, "\r\n")] = 0; fclose(f); }
			f = fopen("/sys/bus/i2c/devices/1-0021/build_id", "r");
			if (f) { if (fgets(bid, sizeof(bid), f)) bid[strcspn(bid, "\r\n")] = 0; fclose(f); }
			if (ver[0]) {
				char fw[72];
				snprintf(fw, sizeof(fw), "v%s%s%s", ver,
					 bid[0] ? " build " : "", bid);
				blobmsg_add_string(&b, "fw", fw);
			}
		}
		blobmsg_close_table(&b, t);
	}
	/* TOF: seated on extension slot 2 (alone, or on the IO module's board)
	 * and its sensor registered with the vin driver. Seated alone is not
	 * enough: a module that was unpowered at boot has no video node until
	 * it is registered late. */
	{
		void *t = blobmsg_open_table(&b, "");

		blobmsg_add_string(&b, "id", "tof");
		blobmsg_add_string(&b, "name", "time-of-flight sensor");
		blobmsg_add_string(&b, "type", "tof");
		blobmsg_add_string(&b, "model", "VL53L9");
		blobmsg_add_u8(&b, "present", st[1] >= 1 && st[1] <= 2 && modules_tof_registered());
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static const struct ubus_method discovery_methods[] = {
	UBUS_METHOD_NOARG("discovery.list", discovery_live),
	UBUS_METHOD_NOARG("discovery.known", discovery_known),
	UBUS_METHOD("discovery.forget", discovery_forget, forget_policy),
};

static struct ubus_object_type discovery_type =
	UBUS_OBJECT_TYPE("regoggles.discovery", discovery_methods);

static struct ubus_object discovery_obj = {
	.name = "regoggles.discovery",
	.type = &discovery_type,
	.methods = discovery_methods,
	.n_methods = ARRAY_SIZE(discovery_methods),
};

static const struct ubus_method sysd_methods[] = {
	UBUS_METHOD_NOARG("sys.info", sysd_info),
	UBUS_METHOD_NOARG("sys.versions", sys_versions),
	UBUS_METHOD("sys.versions.repair", sys_versions_repair, sys_versions_repair_policy),
	UBUS_METHOD_NOARG("sys.peripherals", sysd_peripherals),
	UBUS_METHOD_NOARG("sys.temp", sysd_temp),
	UBUS_METHOD("sys.config", sysd_config, config_policy),
	UBUS_METHOD("sys.time.set", sysd_time_set, timeset_policy),
	UBUS_METHOD("sys.reboot", sysd_reboot, reboot_policy),
	UBUS_METHOD("sys.ssh", sysd_ssh, ssh_policy),
	UBUS_METHOD("sys.led.set", sysd_led_set, led_policy),
	UBUS_METHOD_NOARG("sys.led.list", sysd_led_list),
	UBUS_METHOD("sys.led.config", sysd_led_config, led_config_policy),
	UBUS_METHOD_NOARG("sys.health", sysd_health),
	UBUS_METHOD_NOARG("sys.thermal", sysd_thermal),
	UBUS_METHOD("sys.thermal.set", sysd_thermal_set, thermal_set_policy),
	UBUS_METHOD_NOARG("sys.poweroff", sysd_poweroff),
	UBUS_METHOD("sys.factory.reset", sysd_factory_reset, reset_policy),
	UBUS_METHOD_NOARG("sys.modules", sys_modules),
	UBUS_METHOD("sys.module.power", sys_module_power, mp_policy),
	UBUS_METHOD("sys.usb.mode", sys_usb_mode, usbmode_policy),
	UBUS_METHOD_NOARG("sys.name", sysd_name_get),
	UBUS_METHOD("sys.name.set", sysd_name_set, devname_policy),
	UBUS_METHOD_NOARG("sys.stream", sysd_stream_get),
	UBUS_METHOD("sys.stream.set", sysd_stream_set, stream_policy),
};

static void sysd_term(int sig)
{
	(void)sig;
	uloop_end();
}

static struct ubus_object_type sysd_type =
	UBUS_OBJECT_TYPE("regoggles.system", sysd_methods);

static struct ubus_object sysd_obj = {
	.name = "regoggles.system",
	.type = &sysd_type,
	.methods = sysd_methods,
	.n_methods = ARRAY_SIZE(sysd_methods),
};

int main(void)
{
	regoggles_version_publish("regoggles-sysd");
	signal(SIGPIPE, SIG_IGN);
	/* survive the launching shell (init or an adb relaunch): busybox
	 * has no setsid/nohup and the shell's exit SIGHUPs its children —
	 * the same law otad and sensord already follow */
	signal(SIGHUP, SIG_IGN);
	/* init's shutdown sequence: the indicators go off before the board does
	 * (the companion-requested power-off arrives this way) */
	signal(SIGTERM, sysd_term);
	uloop_init();
	/* ubusd's socket may not exist yet when the S-scripts run at boot
	 * (observed on EVT2: S51-S53 race ubusd startup) — retry briefly
	 * instead of exiting. */
	int tries = 0;
	do {
		/* REGOGGLES_UBUS_SOCK: host tests point at a test ubusd */
		ctx = ubus_connect(getenv("REGOGGLES_UBUS_SOCK"));
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "sysd: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &sysd_obj)) {
		fprintf(stderr, "sysd: ubus_add_object failed\n"); return 1;
	}
	if (wifi_register(ctx))
		return 1;
	if (auth_register(ctx))
		return 1;
	if (bt_register(ctx)) {
		fprintf(stderr, "sysd: bt ubus_add_object failed\n");
		return 1;
	}
	if (ubus_add_object(ctx, &discovery_obj)) {
		fprintf(stderr, "sysd: discovery ubus_add_object failed\n");
		return 1;
	}
	devname_init();		/* the hostname, before anything logs it */
	streamcap_init();
	led_init();
	thermal_init();		/* before health: it owns the temperature thresholds */
	health_init();
	modules_init();
	clock_anchor_load();
	anchor_to.cb = anchor_tick;
	uloop_timeout_set(&anchor_to, 600 * 1000);
	wifi_init();
	mdns_init();	/* responder rides sysd's uloop (was: python pkg) */

	/* boot announcement (power state machine starts at "run") */
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "source", "boot");
	ubus_send_event(ctx, "power.status", evt_b.head);

	uloop_run();
	led_set_shutdown();
	ubus_free(ctx);
	uloop_done();
	return 0;
}
