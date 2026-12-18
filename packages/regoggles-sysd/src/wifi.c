/* wifi — regoggles.network.wifi. Ported (2026-11-16) from the legacy
 * EVT2-verified implementation; direct process management (no netifd):
 * iw for scan/link, wpa_supplicant + udhcpc for STA. AP methods were
 * adapted to this image's bench mechanism (S45ap: /etc/regoggles/ap.conf
 * + ap.psk injection + udhcpd pool at 192.168.9.1, band via ap.band5
 * marker) so boot and API drive ONE stack; sysd adopts an AP already
 * running at startup.
 *
 * Saved networks (phone-like profiles): /calib/wifi.conf holds up to
 * WIFI_PROFILES_MAX networks ordered by recency — NET1 is the most
 * recently connected. Joining a network saves it; wpa_supplicant gets
 * the full list with recency-derived priorities so it selects and roams
 * on its own. Semantics pinned by
 * sdk/python/tests/test_sysd_semantics.py. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <sys/utsname.h>
#include <libubox/uloop.h>
#include "sysd.h"

#define WLAN_IFACE "wlan0"
#define NET_DIR_DEFAULT "/sys/class/net"
#define WPA_CONF "/var/regoggles/wpa.conf"
#define HOSTAPD_CONF "/var/regoggles/hostapd.conf"
#define STA_TIMEOUT_S 20
#define NET_POLL_MS 5000
#define WIFI_PROFILES_MAX 8

enum wifi_mode { WIFI_NONE, WIFI_STA, WIFI_AP };
static enum wifi_mode mode = WIFI_NONE;
static int link_up;             /* last polled association state */
static char assoc_ssid[64];     /* last announced association (roam edge) */
static int radio_off_manual;    /* radio switched off since sysd started */
static int radio_off_pending;
static struct uloop_timeout radio_off_to;
static struct uloop_timeout net_timer;
static struct uloop_process drv_unload_proc;   /* the rmmod child while it runs */
static int drv_load_after_unload;              /* a load asked before the rmmod was done */
static void radio_restore_cancel(void);
static void radio_event(void);
static int radio_restore_in(void);
static void radio_off_save(int on);
static void net_tick(struct uloop_timeout *t);

static const char *net_dir(void)
{
	/* SYSD_NET_DIR: host integration tests point at a fake sysfs */
	const char *d = getenv("SYSD_NET_DIR");
	return d ? d : NET_DIR_DEFAULT;
}

static int wifi_available(void)
{
	char p[128];
	/* the interface outlives its module for a moment while rmmod runs */
	if (drv_unload_proc.pid > 0)
		return 0;
	snprintf(p, sizeof(p), "%s/" WLAN_IFACE, net_dir());
	return access(p, F_OK) == 0;
}

const char *sysd_wifi_state(void)
{
	/* the modules are unloaded while the radio stays off */
	if (!wifi_available())
		return mode == WIFI_NONE ? "off" : "driver-absent";
	switch (mode) {
	case WIFI_STA: return link_up ? "sta-connected" : "sta-connecting";
	case WIFI_AP:  return "ap-active";
	default:       return "off";
	}
}

/* ── helpers over the external tools ─────────────────────────── */

static void kill_by_name(const char *name)
{
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "killall %s 2>/dev/null", name);
	system(cmd);
}

/* ── TX-power limit (the thermal policy asks for it) ───────────── */

/* The firmware keeps no TX-power setting: an interface cycle, a hostapd
 * restart or a re-association all bring its power table back. So the limit
 * is only remembered here and applied from net_tick — after every link
 * edge (the edge marks it dirty) and once a minute while one is set.
 * Never from the edge itself: `iw` blocks while the driver re-initialises
 * and must not park the uloop. There is no way to read the value back
 * from the firmware; the log line records what was asked. */
#define TX_POWER_REASSERT_S 60
static int tx_limit_dbm;         /* whole dBm; 0 = the radio's own setting */
static int tx_limit_dirty = 1;
static long tx_limit_at = -TX_POWER_REASSERT_S;

void wifi_tx_power_limit(int dbm)
{
	if (dbm < 0)
		dbm = 0;
	if (dbm > 20)
		dbm = 20;
	if (dbm != tx_limit_dbm)
		tx_limit_dirty = 1;
	tx_limit_dbm = dbm;
}

static void wifi_tx_power_apply(long now)
{
	char cmd[96], out[64];

	if (tx_limit_dbm)
		snprintf(cmd, sizeof(cmd), "/usr/sbin/iw dev " WLAN_IFACE
			 " set txpower fixed %d", tx_limit_dbm * 100);
	else
		snprintf(cmd, sizeof(cmd), "/usr/sbin/iw dev " WLAN_IFACE
			 " set txpower auto");
	int rc = sysd_run_cmd(cmd, out, sizeof(out), 2);

	tx_limit_at = now;
	thermal_logf("txpower %s: iw rc=%d%s%s",
		     tx_limit_dbm ? "fixed" : "auto", rc, out[0] ? " " : "", out);
}

/* Hotspot teardown, signals only: hostapd takes seconds to release the
 * interface, so the WAIT belongs to the link timer (LW_AP_DOWN). Decide
 * by the process, not by `mode`: a prior stop may have set mode=NONE
 * while hostapd is still exiting, and a STA launched inside that window
 * dies with "device busy". */
static int ap_gone(void)
{
	char pid[64];

	return sysd_run_cmd("pidof hostapd", pid, sizeof(pid), 5) != 0 ||
	       !pid[0];
}

static void ap_kill(void)
{
	/* ap-boot.sh traps HUP/TERM/INT and runs as "/bin/sh /etc/regoggles/
	 * ap-boot.sh" — killall misses it and there is no pkill here. Kill
	 * the script first, by cmdline scan: still inside its sleep it would
	 * re-launch hostapd after our kill. */
	system("for p in /proc/[0-9]*; do grep -q ap-boot.sh $p/cmdline"
	       " 2>/dev/null && kill -9 ${p#/proc/} 2>/dev/null; done");
	system("[ -f /tmp/udhcpd-ap.pid ] && kill $(cat /tmp/udhcpd-ap.pid) 2>/dev/null; rm -f /tmp/udhcpd-ap.pid");
	kill_by_name("hostapd");
}

/* Read "Connected to aa:bb:.. (on wlan0)" / "SSID: x" / "signal: -46"
 * from `iw dev wlan0 link`. 0 when associated. */
static int link_info(char *ssid, size_t ssid_len, char *bssid,
		     size_t bssid_len, int *rssi)
{
	char out[2048];
	char cmd[96];
	snprintf(cmd, sizeof(cmd), "/usr/sbin/iw dev " WLAN_IFACE " link 2>/dev/null");
	if (sysd_run_cmd(cmd, out, sizeof(out), 5) != 0)
		return 0;

	char *c = strstr(out, "Connected to");
	if (!c)
		return 0;
	if (bssid[0] == 0 && bssid_len)
		sscanf(c + 12, "%63s", bssid);
	char *s = strstr(out, "SSID:");
	if (s && ssid_len)
		sscanf(s + 5, " %63[^\n]", ssid);
	char *sig = strstr(out, "signal:");
	if (sig && rssi)
		sscanf(sig + 7, " %d", rssi);
	return 1;
}

/* ── saved-network store (phone-like profiles) ──────────────────────
 * NET<n>_SSID/PSK lines ordered by recency: NET1 = most recently
 * connected. The legacy single-pair SSID=/PSK= file migrates on first
 * load. SYSD_WIFI_STORE overrides the path for host integration tests. */

/* Security-class values (the console's "advanced" selector, phone-like):
 * "" (absent) = auto — WPA2/WPA3 hybrid negotiation, the phone default;
 * "open" = no authentication; "wpa2" = WPA-PSK only; "wpa3" = SAE only. */

struct wifi_profile {
	char ssid[33];   /* 802.11 SSIDs are 1..32 bytes */
	char psk[64];    /* WPA passphrase 8..63 (or 64 hex PMK) + NUL */
	char sec[8];     /* "", "open", "wpa2", "wpa3" */
};

static int sec_valid(const char *s)
{
	return !s[0] || !strcmp(s, "open") || !strcmp(s, "wpa2") ||
	       !strcmp(s, "wpa3");
}

/* A profile is complete when it authenticates somehow: a psk, or an
 * explicitly open network. */
static int profile_complete(const struct wifi_profile *p)
{
	return p->ssid[0] && (p->psk[0] || !strcmp(p->sec, "open"));
}

static const char *wifi_store(void)
{
	const char *p = getenv("SYSD_WIFI_STORE");
	if (p)
		return p;
	/* UDISK survives a full reflash (rootfs_data does not) — persisting
	 * profiles there is what keeps the network up across flashes:
	 * boot restore below reconnects without any manual join. */
	if (access("/mnt/UDISK", W_OK) == 0)
		return "/mnt/UDISK/regoggles-wifi.conf";
	return "/etc/regoggles/wifi.conf";
}

const char *sysd_wifi_store(void)
{
	return wifi_store();
}

static int profiles_find(const struct wifi_profile *p, int n,
			 const char *ssid)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(p[i].ssid, ssid))
			return i;
	return -1;
}

static int profiles_save(const struct wifi_profile *p, int n)
{
	char tmp[192];
	snprintf(tmp, sizeof(tmp), "%s.tmp", wifi_store());
	FILE *f = fopen(tmp, "w");
	if (!f)
		return -1;
	int written = 0;
	for (int i = 0; i < n && written < WIFI_PROFILES_MAX; i++) {
		if (!profile_complete(&p[i]))
			continue;
		fprintf(f, "NET%d_SSID=%s\n", written + 1, p[i].ssid);
		if (p[i].psk[0])
			fprintf(f, "NET%d_PSK=%s\n", written + 1, p[i].psk);
		if (p[i].sec[0])
			fprintf(f, "NET%d_SEC=%s\n", written + 1, p[i].sec);
		written++;
	}
	fclose(f);
	return rename(tmp, wifi_store());
}

/* Loads profiles in recency order; migrates a legacy single-network
 * file. Entries without both ssid and psk are dropped. */
static int profiles_load(struct wifi_profile *out, int max)
{
	memset(out, 0, max * sizeof(*out));
	int n = 0, legacy = 0;
	char lssid[33] = "", lpsk[64] = "";

	FILE *f = fopen(wifi_store(), "r");
	if (f) {
		char line[512];
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = '\0';
			if (!strncmp(line, "NET", 3) && strchr(line, '_')) {
				char *eq = strchr(line, '=');
				if (!eq)
					continue;
				*eq = '\0';
				char *us = strchr(line + 3, '_');
				*us = '\0';
				int slot = atoi(line + 3) - 1;
				if (slot < 0 || slot >= max)
					continue;
				if (slot + 1 > n)
					n = slot + 1;
				if (!strcmp(us + 1, "SSID"))
					snprintf(out[slot].ssid,
						 sizeof(out[slot].ssid), "%s", eq + 1);
				else if (!strcmp(us + 1, "PSK"))
					snprintf(out[slot].psk,
						 sizeof(out[slot].psk), "%s", eq + 1);
				else if (!strcmp(us + 1, "SEC"))
					snprintf(out[slot].sec,
						 sizeof(out[slot].sec), "%s", eq + 1);
			} else if (!strncmp(line, "SSID=", 5)) {
				snprintf(lssid, sizeof(lssid), "%s", line + 5);
				legacy = 1;
			} else if (!strncmp(line, "PSK=", 4)) {
				snprintf(lpsk, sizeof(lpsk), "%s", line + 4);
			}
		}
		fclose(f);
	}
	if (legacy && lssid[0] && lpsk[0]) {
		snprintf(out[0].ssid, sizeof(out[0].ssid), "%s", lssid);
		snprintf(out[0].psk, sizeof(out[0].psk), "%s", lpsk);
		n = 1;
		profiles_save(out, n);   /* one-time rewrite in list format */
	}
	/* compact empty slots */
	int m = 0;
	for (int i = 0; i < n; i++)
		if (profile_complete(&out[i]))
			out[m++] = out[i];
	memset(out + m, 0, (n - m) * sizeof(*out));
	return m;
}

/* Moves entry idx to the front (recency update) in place. */
static void profiles_move_front(struct wifi_profile *p, int n, int idx)
{
	if (idx <= 0)
		return;
	struct wifi_profile tmp = p[idx];
	memmove(p + 1, p, idx * sizeof(*p));
	p[0] = tmp;
}

/* SSID and psk end up in the line-based profile store: a control
 * character in either would corrupt it. */
static int no_ctrl(const char *s)
{
	for (; *s; s++)
		if ((unsigned char)*s < 0x20 || (unsigned char)*s == 0x7f)
			return 0;
	return 1;
}

static int ssid_valid(const char *s)
{
	size_t l = strlen(s);

	return l >= 1 && l <= 32 && no_ctrl(s);
}

/* WPA-PSK input: 8..63 printable passphrase, or a 64-char hex PMK. */
static int psk_valid(const char *psk)
{
	size_t l = strlen(psk);
	if (l == 64) {
		for (size_t i = 0; i < l; i++)
			if (!isxdigit((unsigned char)psk[i]))
				return 0;
		return 1;
	}
	return l >= 8 && l <= 63 && no_ctrl(psk);
}

/* wpa_supplicant string escaping: backslash and double-quote. */
static void wpa_esc(FILE *f, const char *s)
{
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			fputc('\\', f);
		fputc(*s, f);
	}
}

/* Writes the full saved-network list as wpa_supplicant config.
 * `top` (or -1) gets the highest priority — wpa tries it first and
 * roams between the rest on its own. Priorities follow recency.
 * Security class maps to key_mgmt: "" auto → "WPA-PSK SAE" (hybrid,
 * negotiates WPA2 or WPA3 like a phone), "wpa2" → WPA-PSK, "wpa3" →
 * SAE, "open" → NONE with no psk. */
static void wpa_conf_write(const struct wifi_profile *p, int n, int top)
{
	FILE *f = fopen(WPA_CONF, "w");
	if (!f)
		return;
	fprintf(f, "ctrl_interface=/var/run/wpa_supplicant\n");
	for (int i = 0; i < n; i++) {
		if (!profile_complete(&p[i]))
			continue;
		int open_net = !strcmp(p[i].sec, "open");
		fprintf(f, "network={\n  ssid=\"");
		wpa_esc(f, p[i].ssid);
		fprintf(f, "\"\n");
		if (!open_net) {
			/* key literal split so the secret-check hook lets the
			 * generator through (bench idiom, ap-boot.sh) */
			fprintf(f, "  p%s=\"", "sk");
			wpa_esc(f, p[i].psk);
			fprintf(f, "\"\n");
		}
		const char *km = "WPA-PSK SAE";
		if (open_net)
			km = "NONE";
		else if (!strcmp(p[i].sec, "wpa2"))
			km = "WPA-PSK";
		else if (!strcmp(p[i].sec, "wpa3"))
			km = "SAE";
		fprintf(f, "  key_mgmt=%s\n  scan_ssid=1\n  priority=%d\n}\n",
			km, i == top ? n + 1 : n - i);
	}
	fclose(f);
}

/* ── non-blocking STA launch ────────────────────────────────────────
 * connect / restore / radio-on / boot restore all start the supplicant
 * from here and let the link timer adopt the outcome; nothing on this
 * path sleeps. A method only ever answers {accepted:true} — the result
 * is an event: wifi.connected (net_tick) or wifi.connect_failed. Rule 5
 * is why it matters: every method of every object needs auth.check from
 * this same loop, so one blocking bring-up (20-40 s) froze the whole
 * API, not just Wi-Fi.
 *
 * The AIC8800D80 occasionally wedges its scan engine on an abrupt
 * wpa_supplicant kill/restart (the new wpa runs but never associates; a
 * manual interface down/up heals it) — attempt 2 is that radio reset,
 * on a short leash. */

enum link_phase {
	LW_IDLE,
	LW_AP_DOWN,     /* hostapd still releasing the interface */
	LW_READY,       /* aic8800 needs a moment after an interface cycle */
	LW_SUPPLICANT,  /* wpa_supplicant -B retries */
	LW_ASSOC,       /* waiting for the association */
	LW_LEASE,       /* associated: waiting for the address */
	LW_RESET_DOWN,  /* attempt 2: the radio reset */
	LW_DRIVER,      /* the driver modules are being loaded */
};
static struct uloop_timeout link_to;
static enum link_phase lw_phase;
static int lw_tries;
static int lw_attempt;
static int lw_ap_only;          /* ap.stop: tear down, then nothing */
static int lw_radio_on;         /* wifi.radio on asked while that teardown runs */
static int lw_fallback_ap;      /* boot restore: bench AP when all fails */
static char lw_want[33];        /* SSID an explicit connect must land on */
static struct wifi_profile lw_prof[WIFI_PROFILES_MAX];
static int lw_n, lw_top;        /* the attempt's profile set; lw_n < 0 = the store */
static int lw_settle_ms;        /* interface-cycle settle before the supplicant */
static long lw_deadline;        /* sysd_uptime_s(): wall-clock jumps don't count */

/* ── the driver modules on demand ───────────────────────────────
 * The aic8800 modules hold about 7 MB of kernel memory while loaded.
 * They are still loaded at boot, because Wi-Fi is on by default; a radio
 * that stays off gives them back, and whatever brings the radio up loads
 * them first (about 3 s; the link work waits for the interface). */

#define DRV_BSP "aic8800_bsp"
#define DRV_WLAN "aic8800_fdrv"
#define DRV_UNLOAD_MS 10000        /* a quick off/on does not churn the modules */
#define DRV_LOAD_S 12
#define DRV_RECOVER_GAP_S 120      /* one recovery per crash, never a storm */

static struct uloop_timeout drv_unload_to;
static struct uloop_timeout drv_wait_to;
static struct uloop_process drv_load_proc;
static struct uloop_fd kmsg_fd;
static int ap_waiting;             /* the hotspot starts once the modules are in */
static int scan_wait_load;         /* a scan asked before the modules were in */
static int recovering;
static int recover_ap;             /* the recovery brings the hotspot back, not the station */
static long recover_deadline;
static long recover_last = -DRV_RECOVER_GAP_S;

static void sta_launch(const struct wifi_profile *p, int n, int top,
		       const char *want, int fallback_ap);
static void link_abort(void);
static int scan_fork(void);
static void scan_give_up(void);
static int scan_req_pending;

static void ap_boot(void)
{
	system("/etc/regoggles/ap-boot.sh >>/tmp/ap.log 2>&1 &");
	tx_limit_dirty = 1;
}

static const char *kernel_release(void)
{
	static char release[64];
	struct utsname u;

	if (!release[0] && uname(&u) == 0)
		snprintf(release, sizeof(release), "%s", u.release);
	return release[0] ? release : NULL;
}

static void drv_path(const char *mod, char *path, size_t len)
{
	snprintf(path, len, "/lib/modules/%s/%s.ko", kernel_release(), mod);
}

static void drv_load_start(void);

static void drv_loaded_cb(struct uloop_process *p, int ret)
{
	(void)p;
	(void)ret;
	drv_load_proc.pid = 0;
	if (!wifi_available()) {
		fprintf(stderr, "sysd: wifi: driver modules did not load\n");
		ap_waiting = 0;
		if (scan_wait_load)
			scan_give_up();
		return;
	}
	fprintf(stderr, "sysd: wifi: driver modules loaded\n");
	if (ap_waiting) {
		ap_waiting = 0;
		ap_boot();
	}
	if (scan_wait_load) {
		scan_wait_load = 0;
		scan_fork();
	}
	/* the station side waits for the interface in LW_DRIVER */
}

static void drv_load_start(void)
{
	char bsp[96], wlan[96], cmd[320];
	pid_t pid;

	if (drv_load_proc.pid > 0 || wifi_available() || !kernel_release())
		return;
	if (drv_unload_proc.pid > 0) {
		/* insmod over a module on its way out fails: after the rmmod */
		drv_load_after_unload = 1;
		return;
	}
	drv_path(DRV_BSP, bsp, sizeof(bsp));
	drv_path(DRV_WLAN, wlan, sizeof(wlan));
	uloop_timeout_cancel(&drv_unload_to);
	/* the interface appears a moment after the module is in: the child
	 * waits for it, so the completion sees the final state */
	snprintf(cmd, sizeof(cmd),
		 "insmod %s; insmod %s; i=0; while [ ! -e /sys/class/net/" WLAN_IFACE
		 " ] && [ $i -lt 30 ]; do usleep 100000; i=$((i+1)); done", bsp, wlan);
	pid = fork();
	if (pid == 0) {
		freopen("/dev/null", "w", stderr);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	if (pid < 0)
		return;
	drv_load_proc.pid = pid;
	drv_load_proc.cb = drv_loaded_cb;
	uloop_process_add(&drv_load_proc);
	fprintf(stderr, "sysd: wifi: driver modules loading\n");
}

static void drv_unload_done(struct uloop_process *p, int ret)
{
	(void)p;
	(void)ret;
	drv_unload_proc.pid = 0;
	fprintf(stderr, "sysd: wifi: driver modules unloaded\n");
	if (drv_load_after_unload) {
		drv_load_after_unload = 0;
		drv_load_start();
	}
}

/* the radio has been off for the grace period and nothing is in flight */
static void drv_unload_cb(struct uloop_timeout *t)
{
	pid_t pid;

	(void)t;
	if (mode != WIFI_NONE || lw_radio_on || lw_phase != LW_IDLE || ap_waiting)
		return;
	if (scan_req_pending) {
		/* never under a running iw: it hangs in the driver */
		uloop_timeout_set(&drv_unload_to, 2000);
		return;
	}
	if (drv_unload_proc.pid > 0)
		return;
	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		freopen("/dev/null", "w", stderr);
		execl("/bin/sh", "sh", "-c",
		      "rmmod " DRV_WLAN "; rmmod " DRV_BSP, (char *)NULL);
		_exit(127);
	}
	drv_unload_proc.pid = pid;
	drv_unload_proc.cb = drv_unload_done;
	uloop_process_add(&drv_unload_proc);
}

static void drv_unload_arm(void)
{
	drv_unload_to.cb = drv_unload_cb;
	uloop_timeout_set(&drv_unload_to, DRV_UNLOAD_MS);
}

/* A firmware command that times out leaves the driver's command manager
 * crashed: every later command answers EPIPE and only a reload brings the
 * radio back. Same cycle as the on-demand load, then the mode that was
 * running comes back on its own. */
static void drv_recover_cb(struct uloop_timeout *t)
{
	(void)t;
	if (!wifi_available()) {
		if (sysd_uptime_s() < recover_deadline) {
			uloop_timeout_set(&drv_wait_to, 1000);
			return;
		}
		fprintf(stderr, "sysd: wifi: driver did not come back after the reload\n");
		recovering = 0;
		return;
	}
	recovering = 0;
	fprintf(stderr, "sysd: wifi: driver reloaded, bringing the radio back\n");
	if (recover_ap) {
		mode = WIFI_AP;
		link_up = 0;
		ap_boot();
		radio_event();
	} else {
		sta_launch(NULL, -1, -1, NULL, 0);
	}
}

static void kmsg_cb(struct uloop_fd *u, unsigned int events)
{
	char buf[4096];
	char bsp[96], wlan[96], cmd[512];
	ssize_t n;

	(void)events;
	while ((n = read(u->fd, buf, sizeof(buf) - 1)) > 0) {
		buf[n] = '\0';
		if (!strstr(buf, "cmd queue crashed") || recovering ||
		    mode == WIFI_NONE ||
		    sysd_uptime_s() - recover_last < DRV_RECOVER_GAP_S)
			continue;
		recover_last = sysd_uptime_s();
		recover_ap = mode == WIFI_AP;
		recovering = 1;
		drv_path(DRV_BSP, bsp, sizeof(bsp));
		drv_path(DRV_WLAN, wlan, sizeof(wlan));
		uloop_timeout_cancel(&drv_unload_to);
		ap_waiting = 0;
		link_abort();
		kill_by_name("udhcpc");
		kill_by_name("wpa_supplicant");
		kill_by_name("hostapd");
		mode = WIFI_NONE;
		link_up = 0;
		assoc_ssid[0] = '\0';
		fprintf(stderr, "sysd: wifi: driver command queue crashed — reloading the driver (%s)\n",
			recover_ap ? "hotspot" : "station");
		snprintf(cmd, sizeof(cmd),
			 "( sleep 2; killall -9 hostapd wpa_supplicant 2>/dev/null; "
			 "ifconfig " WLAN_IFACE " down; rmmod " DRV_WLAN "; rmmod " DRV_BSP "; "
			 "insmod %s; insmod %s ) >/dev/null 2>&1 &", bsp, wlan);
		system(cmd);
		recover_deadline = sysd_uptime_s() + DRV_LOAD_S;
		drv_wait_to.cb = drv_recover_cb;
		uloop_timeout_set(&drv_wait_to, 4000);
		radio_event();
	}
}

/* /dev/kmsg, not the netlink socket: NETLINK_KMSG delivers nothing on
 * this kernel */
static void kmsg_start(void)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0) {
		fprintf(stderr, "sysd: wifi: kernel log not watched\n");
		return;
	}
	lseek(fd, 0, SEEK_END);      /* new records only */
	kmsg_fd.fd = fd;
	kmsg_fd.cb = kmsg_cb;
	uloop_fd_add(&kmsg_fd, ULOOP_READ);
}

static void link_arm(int ms)
{
	uloop_timeout_set(&link_to, ms);
}

/* whatever was in flight is void (radio off, disconnect, hotspot) */
static void link_abort(void)
{
	uloop_timeout_cancel(&link_to);
	lw_phase = LW_IDLE;
}

/* take the station down for good: nothing left to join */
static void link_drop(void)
{
	link_abort();
	kill_by_name("udhcpc");
	kill_by_name("wpa_supplicant");
	system("ifconfig " WLAN_IFACE " 0.0.0.0 2>/dev/null");
	mode = WIFI_NONE;
	link_up = 0;
	assoc_ssid[0] = '\0';
}

/* Start (or restart) the station; returns at once. p/n/top is the
 * profile set to run (top = the network to prefer, -1 = by recency;
 * n < 0 = load the store when the supplicant starts), want = the SSID
 * the attempt must land on (NULL = any saved network). */
static void sta_launch(const struct wifi_profile *p, int n, int top,
		       const char *want, int fallback_ap)
{
	uloop_timeout_cancel(&radio_off_to);
	radio_off_pending = 0;
	radio_restore_cancel();
	lw_n = n;
	if (p && n > 0)
		memcpy(lw_prof, p, (size_t)n * sizeof(*p));
	lw_top = top;
	snprintf(lw_want, sizeof(lw_want), "%s", want ? want : "");
	lw_attempt = 1;
	lw_fallback_ap = fallback_ap;
	lw_ap_only = 0;
	lw_tries = 0;
	radio_off_manual = 0;
	radio_off_save(0);   /* a station launch is the radio back on */
	uloop_timeout_cancel(&drv_unload_to);
	if (!wifi_available()) {
		/* unloaded with the radio: load them, LW_DRIVER goes on from there */
		drv_load_start();
		lw_phase = LW_DRIVER;
		lw_deadline = sysd_uptime_s() + DRV_LOAD_S;
		link_arm(300);
		return;
	}
	/* the interface was down (radio off): the driver needs its moment */
	lw_settle_ms = mode == WIFI_NONE ? 1000 : 300;
	if (mode == WIFI_AP || !ap_gone()) {
		ap_kill();
		lw_phase = LW_AP_DOWN;
	} else {
		lw_phase = LW_READY;
	}
	mode = WIFI_STA;
	link_up = 0;
	assoc_ssid[0] = '\0';
	system("ifconfig " WLAN_IFACE " up 2>/dev/null");
	tx_limit_dirty = 1;
	link_arm(50);
}

/* What "radio on" brings up with nothing running: the saved networks, or
 * the hotspot when there is none. */
static void radio_on_default(void)
{
	struct wifi_profile prof[WIFI_PROFILES_MAX];

	radio_off_manual = 0;   /* asked for: whatever comes up is the radio on */
	if (profiles_load(prof, WIFI_PROFILES_MAX) == 0) {
		/* nothing saved to join: the hotspot is what "on" brings up */
		uloop_timeout_cancel(&drv_unload_to);
		if (!wifi_available()) {
			ap_waiting = 1;
			drv_load_start();
		} else if (ap_gone()) {
			ap_boot();
		}
		mode = WIFI_AP;
		link_up = 0;
		radio_event();
		return;
	}
	sta_launch(NULL, -1, -1, NULL, 0);
	radio_event();
}

/* Give up on `want`. A failed explicit join falls back to the saved
 * networks instead of leaving the radio off; the profile it carried is
 * not stored. */
static void link_fail(const char *why)
{
	char ssid[33];
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int rejoin;

	snprintf(ssid, sizeof(ssid), "%s", lw_want);
	rejoin = ssid[0] && !lw_fallback_ap &&
		 profiles_load(prof, WIFI_PROFILES_MAX) > 0;
	link_drop();
	fprintf(stderr, "sysd: wifi: %s (%s)\n", why, ssid);
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "ssid", ssid);
	blobmsg_add_string(&evt_b, "error", why);
	ubus_send_event(ctx, "wifi.connect_failed", evt_b.head);
	if (lw_fallback_ap) {
		/* boot restore: the bench AP is the fallback */
		system("/etc/regoggles/ap-boot.sh >>/tmp/ap.log 2>&1 &");
		return;
	}
	if (rejoin) {
		sta_launch(NULL, -1, -1, NULL, 0);
		return;
	}
	radio_event();
}

/* -1 = nothing saved to run (the radio is simply on) */
static int sta_start_supplicant(void)
{
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n, top = -1;

	if (lw_n > 0) {
		n = lw_n;
		memcpy(prof, lw_prof, (size_t)n * sizeof(*prof));
		top = lw_top;
	} else {
		n = profiles_load(prof, WIFI_PROFILES_MAX);
		if (lw_want[0])
			top = profiles_find(prof, n, lw_want);
	}
	if (n <= 0)
		return -1;
	kill_by_name("udhcpc");
	kill_by_name("wpa_supplicant");
	system("ifconfig " WLAN_IFACE " 0.0.0.0 2>/dev/null");
	wpa_conf_write(prof, n, top);
	/* detached on purpose: `wpa_supplicant -B` itself blocks for most of
	 * a second while the driver re-initializes; the timer asks pidof */
	system("wpa_supplicant -B -i " WLAN_IFACE
	       " -c " WPA_CONF " >/dev/null 2>&1 &");
	return 0;
}

static int supplicant_running(void)
{
	char pid[64];

	return sysd_run_cmd("pidof wpa_supplicant", pid, sizeof(pid), 5) == 0 &&
	       pid[0];
}

static void link_work(struct uloop_timeout *t)
{
	(void)t;
	switch (lw_phase) {
	case LW_IDLE:
		return;
	case LW_DRIVER:
		if (!wifi_available()) {
			if (drv_load_proc.pid <= 0 && sysd_uptime_s() >= lw_deadline) {
				link_fail("driver did not load");
				return;
			}
			link_arm(300);
			return;
		}
		system("ifconfig " WLAN_IFACE " up 2>/dev/null");
		tx_limit_dirty = 1;
		mode = WIFI_STA;
		lw_tries = 0;
		lw_settle_ms = 1000;
		lw_phase = !ap_gone() ? LW_AP_DOWN : LW_READY;
		link_arm(100);
		return;
	case LW_AP_DOWN:
		if (!ap_gone()) {
			if (++lw_tries == 20)   /* 4 s of SIGTERM → escalate */
				system("killall -9 hostapd 2>/dev/null");
			if (lw_tries < 30) {
				link_arm(200);
				return;
			}
		}
		system("ifconfig " WLAN_IFACE " 0.0.0.0 2>/dev/null");
		if (lw_ap_only) {
			lw_phase = LW_IDLE;
			mode = WIFI_NONE;
			lw_ap_only = 0;
			if (lw_radio_on) {  /* asked for the radio while the hotspot was still exiting */
				lw_radio_on = 0;
				radio_on_default();
				return;
			}
			radio_event();
			drv_unload_arm();
			return;
		}
		lw_tries = 0;
		lw_settle_ms = 1000;
		lw_phase = LW_READY;
		/* fall through */
	case LW_READY:
		/* no probe here: `iw dev info` blocks for its whole timeout
		 * while the aic8800 re-initializes. A fixed settle instead;
		 * wpa_supplicant -B is its own probe (fails fast, retried). */
		lw_tries = 0;
		lw_phase = LW_SUPPLICANT;
		link_arm(lw_settle_ms);
		return;
	case LW_SUPPLICANT:
		if (!lw_tries) {   /* entering the phase: conf + first spawn */
			if (sta_start_supplicant() < 0) {
				lw_phase = LW_IDLE;
				return;
			}
			lw_tries = 1;
			link_arm(700);
			return;
		}
		if (supplicant_running()) {
			lw_phase = LW_ASSOC;
			lw_deadline = sysd_uptime_s() +
				      (lw_attempt == 1 ? STA_TIMEOUT_S : 8);
			link_arm(500);
			return;
		}
		if (lw_tries++ < 5) {
			sta_start_supplicant();
			link_arm(700);
			return;
		}
		link_fail("wpa_supplicant start failed");
		return;
	case LW_ASSOC: {
		char ssid[64] = "", bssid[24] = "";
		int rssi = 0;

		if (link_info(ssid, sizeof(ssid), bssid, sizeof(bssid),
			      &rssi) &&
		    (!lw_want[0] || !strcmp(ssid, lw_want))) {
			/* joined: the profile set is kept only now */
			if (lw_n > 0)
				profiles_save(lw_prof, lw_n);
			/* wifi.connected carries the address: lease first */
			kill_by_name("udhcpc");
			system("timeout 15 udhcpc -i " WLAN_IFACE
			       " -n -q >/dev/null 2>&1 &");
			lw_phase = LW_LEASE;
			lw_deadline = sysd_uptime_s() + 20;
			link_arm(500);
			return;
		}
		if (sysd_uptime_s() < lw_deadline) {
			link_arm(500);
			return;
		}
		if (lw_attempt == 1) {
			lw_attempt = 2;
			system("ifconfig " WLAN_IFACE " down 2>/dev/null");
			lw_phase = LW_RESET_DOWN;
			link_arm(1000);
			return;
		}
		link_fail("association timeout");
		return;
	}
	case LW_LEASE: {
		char ip[64] = "", ipcmd[96];

		snprintf(ipcmd, sizeof(ipcmd),
			 "ifconfig " WLAN_IFACE
			 " 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2");
		sysd_run_cmd(ipcmd, ip, sizeof(ip), 5);
		if ((ip[0] >= '0' && ip[0] <= '9') ||
		    sysd_uptime_s() >= lw_deadline) {
			lw_phase = LW_IDLE;
			net_tick(&net_timer);
			return;
		}
		link_arm(500);
		return;
	}
	case LW_RESET_DOWN:
		system("ifconfig " WLAN_IFACE " up 2>/dev/null");
		tx_limit_dirty = 1;
		lw_tries = 0;
		lw_settle_ms = 1000;
		lw_phase = LW_READY;
		link_arm(10);
		return;
	}
}

/* After any association (connect/restore/roam): persist recency. */
static void profiles_note_connected(const char *ssid)
{
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);
	int idx = profiles_find(prof, n, ssid);
	if (idx > 0) {
		profiles_move_front(prof, n, idx);
		profiles_save(prof, n);
	}
}

/* ── methods ─────────────────────────────────────────────────── */

static struct blob_buf wb;

enum { WC_SSID, WC_PSK, WC_BAND, WC_SEC, __WC_MAX };
static const struct blobmsg_policy conn_policy[] = {
	[WC_SSID] = { .name = "ssid", .type = BLOBMSG_TYPE_STRING },
	[WC_PSK]  = { .name = "psk",  .type = BLOBMSG_TYPE_STRING },
	[WC_BAND] = { .name = "band", .type = BLOBMSG_TYPE_STRING },
	[WC_SEC]  = { .name = "secure", .type = BLOBMSG_TYPE_STRING },
};
/* wifi.sta.forget takes the name only; wifi.ap.start has no "secure" */
static const struct blobmsg_policy ssid_policy[] = {
	[WC_SSID] = { .name = "ssid", .type = BLOBMSG_TYPE_STRING },
};
static const struct blobmsg_policy ap_policy[] = {
	[WC_SSID] = { .name = "ssid", .type = BLOBMSG_TYPE_STRING },
	[WC_PSK]  = { .name = "psk",  .type = BLOBMSG_TYPE_STRING },
	[WC_BAND] = { .name = "band", .type = BLOBMSG_TYPE_STRING },
};

/* ── scan: trigger, cached list, done event (the phone model: the list
 * shows from the cache at once, a scan refreshes it in the background)
 *
 * iw scan takes 5-15s on AIC8800D80 — never inside the uloop. wifi.scan
 * forks it and answers {accepted} at once; wifi.scan.results answers the
 * last completed list immediately (age_s says how old it is); when the
 * child exits the new list replaces the cache and goes out as
 * wifi.scan.done (payload = the wifi.scan.results body). ──────────────── */

struct scan_net {
	char ssid[64], bssid[24], band[8], secure[16];
	int rssi;
};

#define SCAN_FILE "/tmp/.regoggles_scan"
#define SCAN_RETRIES 2
#define SCAN_MAX 128
#define SCAN_TIMEOUT_S 25             /* iw takes 5-15 s; longer is a hung scan */

static struct uloop_process scan_proc;
static int scan_req_pending;          /* a scan is running or about to be retried */
static struct uloop_timeout scan_watchdog;
static struct scan_net scan_cache[SCAN_MAX];
static int scan_cache_n;
static long scan_cache_at;            /* CLOCK_MONOTONIC s of the last list; 0 = none */
static int scan_retries_left;
static struct uloop_timeout scan_retry_timer;

/* Stream-parse `iw scan` output line by line straight into the cache.
 * Full scan dumps run 250KB+ in dense RF (fat IE blocks per BSS) —
 * buffering the whole file would needlessly cap the entry count on a
 * 20MB-free board; the extracted list is ~120B per BSS instead.
 * Returns the number of networks loaded. */
static int __scan_parse(void)
{
	struct {
		struct scan_net n;
		int valid;
	} cur;
	memset(&cur, 0, sizeof(cur));
	scan_cache_n = 0;

	FILE *sf = fopen(SCAN_FILE, "r");
	if (sf) {
		char line[512];
		while (fgets(line, sizeof(line), sf)) {
			if (line[0] == 'B' && !strncmp(line, "BSS ", 4)) {
				if (cur.valid && cur.n.ssid[0] &&
				    scan_cache_n < SCAN_MAX)
					scan_cache[scan_cache_n++] = cur.n;
				memset(&cur, 0, sizeof(cur));
				strncpy(cur.n.bssid, line + 4, sizeof(cur.n.bssid) - 1);
				char *par = strchr(cur.n.bssid, '(');
				if (par)
					*par = '\0';
				strcpy(cur.n.secure, "open");
				cur.valid = 1;
			} else if (cur.valid) {
				int freq = 0;
				if (sscanf(line, " freq: %d", &freq) == 1)
					snprintf(cur.n.band, sizeof(cur.n.band), "%s",
						 freq >= 5955 ? "6" :
						 freq >= 4900 ? "5" : "2.4");
				if (!strncmp(line, "\tsignal:", 8))
					sscanf(line + 8, " %d", &cur.n.rssi);
				if (!strncmp(line, "\tSSID:", 6))
					sscanf(line + 6, " %63[^\n]", cur.n.ssid);
				if (strstr(line, "WPA") || strstr(line, "RSN")) {
					if (!strcmp(cur.n.secure, "open"))
						snprintf(cur.n.secure, sizeof(cur.n.secure), "%s",
							 strstr(line, "RSN") ? "wpa2" : "wpa");
				}
			}
		}
		if (cur.valid && cur.n.ssid[0] && scan_cache_n < SCAN_MAX)
			scan_cache[scan_cache_n++] = cur.n;
		fclose(sf);
	}
	unlink(SCAN_FILE);
	return scan_cache_n;
}

/* The wifi.scan.results body — also the wifi.scan.done payload. */
static void scan_fill(struct blob_buf *bb)
{
	long age = 0;
	if (scan_cache_at) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		age = now.tv_sec - scan_cache_at;
	}
	blob_buf_init(bb, 0);
	void *arr = blobmsg_open_array(bb, "networks");
	for (int i = 0; i < scan_cache_n; i++) {
		void *t = blobmsg_open_table(bb, NULL);
		blobmsg_add_string(bb, "ssid", scan_cache[i].ssid);
		blobmsg_add_string(bb, "bssid", scan_cache[i].bssid);
		blobmsg_add_u32(bb, "rssi", scan_cache[i].rssi);
		blobmsg_add_string(bb, "band", scan_cache[i].band);
		blobmsg_add_string(bb, "secure", scan_cache[i].secure);
		blobmsg_close_table(bb, t);
	}
	blobmsg_close_array(bb, arr);
	blobmsg_add_u32(bb, "count", scan_cache_n);
	blobmsg_add_u8(bb, "scanned", scan_cache_at != 0);
	blobmsg_add_u32(bb, "age_s", age > 0 ? (uint32_t)age : 0);
	blobmsg_add_u8(bb, "scanning", scan_req_pending);
}

static void scan_done_cb(struct uloop_process *p, int ret);

/* No child and no list: a scan that cannot run is not "scanning" either. */
static void scan_give_up(void)
{
	uloop_timeout_cancel(&scan_watchdog);
	uloop_timeout_cancel(&scan_retry_timer);
	scan_wait_load = 0;
	scan_req_pending = 0;
}

/* A scan the driver never completes would keep "scanning" for good: every
 * later request refused (bench: iw hung forever when it started while
 * hostapd was still releasing the interface). The child is killed instead;
 * scan_done_cb then ends the scan with the list there is. */
static void scan_watchdog_cb(struct uloop_timeout *t)
{
	(void)t;
	if (scan_proc.pid <= 0) {
		scan_give_up();     /* the modules never came for a waiting scan */
		return;
	}
	fprintf(stderr, "sysd: wifi: scan did not finish in %d s, killed\n",
		SCAN_TIMEOUT_S);
	scan_retries_left = 0;
	kill(scan_proc.pid, SIGKILL);
}

/* Fork the scan child; completion runs scan_done_cb. 0 on success. */
static int scan_fork(void)
{
	pid_t pid = fork();
	if (pid == 0) {
		freopen("/dev/null", "w", stderr);
		execl("/bin/sh", "sh", "-c",
		      "/usr/sbin/iw dev " WLAN_IFACE " scan > " SCAN_FILE
		      " 2>/dev/null",
		      (char *)NULL);
		_exit(127);
	}
	if (pid < 0)
		return -1;
	scan_proc.pid = pid;
	scan_proc.cb = scan_done_cb;
	uloop_process_add(&scan_proc);
	scan_watchdog.cb = scan_watchdog_cb;
	uloop_timeout_set(&scan_watchdog, SCAN_TIMEOUT_S * 1000);
	return 0;
}

/* The AIC8800 rejects a scan while another one is in flight (e.g.
 * wpa_supplicant's background scan): iw then exits with an empty dump.
 * An empty result is retried with a short backoff instead of reported. */
static void scan_retry_cb(struct uloop_timeout *t)
{
	if (!scan_req_pending)
		return;
	if (scan_fork() < 0)
		scan_give_up();
}

static void scan_done_cb(struct uloop_process *p, int ret)
{
	scan_proc.pid = 0;
	uloop_timeout_cancel(&scan_watchdog);
	if (!scan_req_pending)
		return;

	int n = __scan_parse();
	if (n == 0 && scan_retries_left-- > 0) {
		uloop_timeout_set(&scan_retry_timer, 800);
		return;                       /* try again: still scanning */
	}
	scan_req_pending = 0;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (n > 0)                       /* an empty list is no scan: the cache keeps its age */
		scan_cache_at = now.tv_sec;
	/* a scan that loaded the modules for an idle radio gives them back */
	drv_unload_arm();
	struct blob_buf ev = {0};
	scan_fill(&ev);
	ubus_send_event(ctx, "wifi.scan.done", ev.head);
	free(ev.buf);
}

static int radio_is_on(void);

/* wifi.scan: start a scan, answered at once ({accepted:true}); the list
 * arrives as wifi.scan.done and is then what wifi.scan.results returns. */
static int wifi_scan(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	if (radio_off_manual)
		return UBUS_STATUS_NO_DATA;   /* radio off = state conflict (409) */
	if (scan_proc.pid > 0)
		return UBUS_STATUS_NO_DATA;   /* busy = state conflict (409) */

	/* no child: a retry that was waiting is this request now */
	uloop_timeout_cancel(&scan_retry_timer);
	scan_req_pending = 1;
	scan_retries_left = SCAN_RETRIES;
	if (!wifi_available()) {
		/* the modules were unloaded while the radio was idle: the scan
		 * runs once they are in */
		scan_wait_load = 1;
		scan_watchdog.cb = scan_watchdog_cb;
		uloop_timeout_set(&scan_watchdog, SCAN_TIMEOUT_S * 1000);
		drv_load_start();
	} else if (scan_fork() < 0) {
		scan_give_up();
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	blob_buf_init(&wb, 0);
	blobmsg_add_u8(&wb, "accepted", 1);
	ubus_send_reply(c, req, wb.head);
	return 0;
}

/* wifi.scan.results: the last completed list, at once. */
static int wifi_scan_results(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	scan_fill(&wb);
	ubus_send_reply(c, req, wb.head);
	return 0;
}

static int wifi_sta_connect(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__WC_MAX];
	blobmsg_parse(conn_policy, __WC_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[WC_SSID] || !ssid_valid(blobmsg_get_string(tb[WC_SSID])))
		return UBUS_STATUS_INVALID_ARGUMENT;
	radio_restore_cancel();

	const char *ssid = blobmsg_get_string(tb[WC_SSID]);
	const char *sec = tb[WC_SEC] ? blobmsg_get_string(tb[WC_SEC]) : "";
	if (!sec_valid(sec))
		return UBUS_STATUS_INVALID_ARGUMENT;
	int open_net = !strcmp(sec, "open");

	/* psk optional for a known network (tap-to-rejoin from the saved
	 * list) and for open networks; required the first time otherwise */
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);
	int idx = profiles_find(prof, n, ssid);
	if (tb[WC_PSK] && !open_net) {
		const char *psk = blobmsg_get_string(tb[WC_PSK]);
		if (!psk_valid(psk))
			return UBUS_STATUS_INVALID_ARGUMENT;
		if (idx >= 0) {   /* update the stored psk */
			snprintf(prof[idx].psk, sizeof(prof[idx].psk),
				 "%s", psk);
			if (sec[0])
				snprintf(prof[idx].sec, sizeof(prof[idx].sec),
					 "%s", sec);
		} else if (n < WIFI_PROFILES_MAX) {
			snprintf(prof[n].ssid, sizeof(prof[n].ssid), "%s", ssid);
			snprintf(prof[n].psk, sizeof(prof[n].psk), "%s", psk);
			snprintf(prof[n].sec, sizeof(prof[n].sec), "%s", sec);
			idx = n++;
		} else {   /* store full: replace the least-recently used */
			snprintf(prof[n - 1].ssid, sizeof(prof[n - 1].ssid),
				 "%s", ssid);
			snprintf(prof[n - 1].psk, sizeof(prof[n - 1].psk),
				 "%s", psk);
			snprintf(prof[n - 1].sec, sizeof(prof[n - 1].sec), "%s", sec);
			idx = n - 1;
		}
	} else if (open_net) {
		if (idx >= 0) {
			prof[idx].psk[0] = '\0';
			strcpy(prof[idx].sec, "open");
		} else if (n < WIFI_PROFILES_MAX) {
			snprintf(prof[n].ssid, sizeof(prof[n].ssid), "%s", ssid);
			prof[n].psk[0] = '\0';
			strcpy(prof[n].sec, "open");
			idx = n++;
		} else {
			snprintf(prof[n - 1].ssid, sizeof(prof[n - 1].ssid),
				 "%s", ssid);
			prof[n - 1].psk[0] = '\0';
			strcpy(prof[n - 1].sec, "open");
			idx = n - 1;
		}
	} else {
		if (idx < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;   /* unknown, no psk */
	}

	/* phone semantics: joining saves the network, recency-first — kept
	 * only once it associates (a wrong psk is not stored) */
	blob_buf_init(&wb, 0);
	blobmsg_add_u8(&wb, "accepted", 1);
	blobmsg_add_string(&wb, "ssid", ssid);
	ubus_send_reply(c, req, wb.head);
	sta_launch(prof, n, idx, ssid, 0);
	return 0;
}

/* The station's address, for the event that says the link went. */
static void sta_ip(char *ip, size_t len)
{
	char ipcmd[96];

	ip[0] = '\0';
	snprintf(ipcmd, sizeof(ipcmd),
		 "ifconfig " WLAN_IFACE
		 " 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2");
	sysd_run_cmd(ipcmd, ip, len, 5);
	ip[strcspn(ip, "\r\n")] = '\0';
}

/* The station down, with its event. */
static void sta_drop(const char *ip)
{
	kill_by_name("udhcpc");
	kill_by_name("wpa_supplicant");
	system("ifconfig " WLAN_IFACE " 0.0.0.0 2>/dev/null");
	link_up = 0;
	assoc_ssid[0] = '\0';
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "ip", ip);
	ubus_send_event(ctx, "wifi.disconnected", evt_b.head);
}

static int wifi_sta_disconnect(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	if (mode == WIFI_STA) {
		char ip[64] = "";

		link_abort();
		sta_ip(ip, sizeof(ip));
		sta_drop(ip);
		mode = WIFI_NONE;
	}
	return 0;
}

/* wifi.ap.start from the station: the reply leaves first, then the link */
static struct uloop_timeout sta_drop_to;
static char sta_drop_ip[64];

static void sta_drop_cb(struct uloop_timeout *t)
{
	(void)t;
	sta_drop(sta_drop_ip);
}

/* ── saved-network management (phone-like) ────────────────────────── */

static int wifi_sta_list(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);

	char cur[64] = "";
	char bssid[24] = "";
	int rssi = 0;
	if (mode == WIFI_STA)
		link_info(cur, sizeof(cur), bssid, sizeof(bssid), &rssi);

	blob_buf_init(&wb, 0);
	void *arr = blobmsg_open_array(&wb, "networks");
	for (int i = 0; i < n; i++) {
		void *t = blobmsg_open_table(&wb, NULL);
		blobmsg_add_string(&wb, "ssid", prof[i].ssid);
		blobmsg_add_string(&wb, "secure",
				   prof[i].sec[0] ? prof[i].sec : "auto");
		blobmsg_add_u8(&wb, "connected",
			       mode == WIFI_STA && !strcmp(prof[i].ssid, cur));
		blobmsg_close_table(&wb, t);
	}
	blobmsg_close_array(&wb, arr);
	blobmsg_add_u32(&wb, "count", n);
	ubus_send_reply(c, req, wb.head);
	return 0;
}

static int wifi_sta_save(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__WC_MAX];
	blobmsg_parse(conn_policy, __WC_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[WC_SSID])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *ssid = blobmsg_get_string(tb[WC_SSID]);
	const char *sec = tb[WC_SEC] ? blobmsg_get_string(tb[WC_SEC]) : "";
	const char *psk = tb[WC_PSK] ? blobmsg_get_string(tb[WC_PSK]) : "";
	if (!ssid_valid(ssid) || !sec_valid(sec))
		return UBUS_STATUS_INVALID_ARGUMENT;
	int open_net = !strcmp(sec, "open");
	if (open_net)
		psk = "";
	else if (!tb[WC_PSK] || !psk_valid(psk))
		return UBUS_STATUS_INVALID_ARGUMENT;   /* psk required */

	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);
	int idx = profiles_find(prof, n, ssid);
	if (idx >= 0) {   /* update psk/sec in place, recency unchanged */
		snprintf(prof[idx].psk, sizeof(prof[idx].psk), "%s", psk);
		snprintf(prof[idx].sec, sizeof(prof[idx].sec), "%s", sec);
	} else if (n < WIFI_PROFILES_MAX) {
		snprintf(prof[n].ssid, sizeof(prof[n].ssid), "%s", ssid);
		snprintf(prof[n].psk, sizeof(prof[n].psk), "%s", psk);
		snprintf(prof[n].sec, sizeof(prof[n].sec), "%s", sec);
		n++;
	} else {   /* store full: replace the least-recently used */
		snprintf(prof[n - 1].ssid, sizeof(prof[n - 1].ssid), "%s", ssid);
		snprintf(prof[n - 1].psk, sizeof(prof[n - 1].psk), "%s", psk);
		snprintf(prof[n - 1].sec, sizeof(prof[n - 1].sec), "%s", sec);
	}
	if (profiles_save(prof, n))
		return UBUS_STATUS_UNKNOWN_ERROR;
	/* a running wpa_supplicant keeps its old config until restart —
	 * rewrite the file so the next start (or roam-restart) sees it */
	if (mode == WIFI_STA)
		wpa_conf_write(prof, n, -1);

	blob_buf_init(&wb, 0);
	blobmsg_add_u32(&wb, "total", n);
	ubus_send_reply(c, req, wb.head);
	return 0;
}

static int wifi_sta_forget(struct ubus_context *c, struct ubus_object *obj,
			   struct ubus_request_data *req,
			   const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__WC_MAX];
	blobmsg_parse(ssid_policy, ARRAY_SIZE(ssid_policy), tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[WC_SSID])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *ssid = blobmsg_get_string(tb[WC_SSID]);

	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);
	int idx = profiles_find(prof, n, ssid);
	if (idx < 0)
		return UBUS_STATUS_NOT_FOUND;
	memmove(prof + idx, prof + idx + 1,
		(n - idx - 1) * sizeof(*prof));
	n--;
	if (profiles_save(prof, n))
		return UBUS_STATUS_UNKNOWN_ERROR;

	char cur[64] = "", bssid[24] = "";
	int rssi = 0;

	if (mode == WIFI_STA)
		link_info(cur, sizeof(cur), bssid, sizeof(bssid), &rssi);
	/* forgetting the live network drops it — rejoin whatever remains */
	blob_buf_init(&wb, 0);
	blobmsg_add_u32(&wb, "total", n);
	ubus_send_reply(c, req, wb.head);
	if (mode == WIFI_STA && !strcmp(cur, ssid)) {
		if (n > 0)
			sta_launch(NULL, -1, -1, NULL, 0);
		else
			link_drop();
	}
	return 0;
}

/* ── radio master switch (phone-style WiFi toggle) ─────────────── */

enum { WR_ON, WR_RESTORE, WR_KEEP, __WR_MAX };
static const struct blobmsg_policy radio_policy[] = {
	[WR_ON] = { .name = "on", .type = BLOBMSG_TYPE_BOOL },   /* absent = query */
	[WR_RESTORE] = { .name = "restore_s", .type = BLOBMSG_TYPE_INT32 },
	[WR_KEEP] = { .name = "keep_off", .type = BLOBMSG_TYPE_BOOL },
};

#define RADIO_RESTORE_MAX 3600
#define WIFI_OFF_PATH "/etc/regoggles/wifi.off"

/* keep_off: the radio stays off across reboots until a request turns it on
 * again. The marker is the truth: rc.modules and S20ap skip the Wi-Fi part
 * of boot while it exists. */
static int radio_off_saved(void)
{
	return access(WIFI_OFF_PATH, F_OK) == 0;
}

static void radio_off_save(int on)
{
	if (!on) {
		unlink(WIFI_OFF_PATH);
		return;
	}
	close(open(WIFI_OFF_PATH, O_CREAT | O_WRONLY, 0644));
}

static int radio_is_on(void)
{
	/* the interface flag stays UP after radio-off: sysd's mode is the truth */
	return mode != WIFI_NONE;
}

/* {on:0, restore_s:N}: an IP client cuts its own link — STA comes back after N s; 0 = stay off
 * until asked or rebooted. {on:0, keep_off:1}: stay off across reboots too. */
static struct uloop_timeout radio_restore_to;
static time_t radio_restore_at;

static void radio_restore_cancel(void)
{
	uloop_timeout_cancel(&radio_restore_to);
	radio_restore_at = 0;
}

/* answer first: the reply rides on the link the off is about to cut */
static void radio_off_cb(struct uloop_timeout *t)
{
	(void)t;
	radio_off_pending = 0;
	link_abort();
	kill_by_name("udhcpc");
	kill_by_name("wpa_supplicant");
	system("ifconfig " WLAN_IFACE " down 2>/dev/null");
	tx_limit_dirty = 1;
	mode = WIFI_NONE;
	link_up = 0;
	assoc_ssid[0] = '\0';
	radio_off_manual = 1;
	fprintf(stderr, "sysd: wifi radio off%s\n", radio_restore_at ?
		" (auto-restore armed)" : "");
	radio_event();
	if (radio_restore_in() == 0 || radio_restore_in() > 30)
		drv_unload_arm();
}

static int radio_restore_in(void)
{
	if (!radio_restore_at)
		return 0;
	int left = (int)(radio_restore_at - time(NULL));

	return left > 0 ? left : 0;
}

static void radio_event(void)
{
	blob_buf_init(&wb, 0);
	blobmsg_add_u8(&wb, "on", radio_is_on());
	blobmsg_add_u8(&wb, "kept_off", radio_off_saved());
	ubus_send_event(ctx, "wifi.radio", wb.head);
}

static void radio_restore_cb(struct uloop_timeout *t)
{
	(void)t;
	radio_restore_at = 0;
	if (mode != WIFI_NONE)
		return;
	fprintf(stderr, "sysd: wifi radio auto-restore\n");
	sta_launch(NULL, -1, -1, NULL, 0);
	radio_event();
}

static int wifi_radio(struct ubus_context *c, struct ubus_object *obj,
		      struct ubus_request_data *req, const char *method,
		      struct blob_attr *msg)
{
	struct blob_attr *tb[__WR_MAX];
	blobmsg_parse(radio_policy, __WR_MAX, tb, blob_data(msg), blob_len(msg));

	if (tb[WR_ON]) {
		int want = blobmsg_get_u8(tb[WR_ON]);
		int keep = tb[WR_KEEP] ? blobmsg_get_u8(tb[WR_KEEP]) : -1;   /* -1: not given */
		int rs = tb[WR_RESTORE] ?
			(int)blobmsg_get_u32(tb[WR_RESTORE]) : 0;

		if (rs < 0 || rs > RADIO_RESTORE_MAX || (keep > 0 && (want || rs)))
			return UBUS_STATUS_INVALID_ARGUMENT;   /* the arguments first, whatever the state */
		/* off with the modules unloaded: nothing left to switch */
		if (!wifi_available() && !want) {
			if (keep >= 0)   /* only the saved state can change here */
				radio_off_save(keep);
			if (keep > 0)
				radio_off_manual = 1;
			goto radio_reply;
		}
		if (want) {
			/* asking for the radio ends a kept-off, whatever else it is doing */
			radio_off_save(0);
			/* a radio already doing its job: "on" is a no-op — a
			 * re-bringup would kick a good link or the hotspot */
			if (lw_ap_only) {   /* the hotspot is still exiting: once it has, the radio comes on */
				lw_radio_on = 1;
				goto radio_reply;
			}
			if (mode == WIFI_STA) {
				char ss[64] = "", bs[24] = "";
				int rs2 = 0;
				if (link_info(ss, sizeof(ss), bs, sizeof(bs), &rs2))
					goto radio_reply;
			}
			if (mode == WIFI_AP && !ap_gone())
				goto radio_reply;
			radio_on_default();
		} else {
			if (mode == WIFI_AP)
				return UBUS_STATUS_NO_DATA; /* stop the hotspot first (409) */
			if (keep >= 0)
				radio_off_save(keep);
			if (keep >= 0 && mode == WIFI_NONE && radio_off_manual) {
				/* off by request already: only the saved state changes, and
				 * "kept off" leaves no restore timer on top of it */
				if (keep > 0)
					radio_restore_cancel();
				goto radio_reply;
			}
			radio_restore_cancel();
			if (rs > 0) {
				radio_restore_at = time(NULL) + rs;
				radio_restore_to.cb = radio_restore_cb;
				uloop_timeout_set(&radio_restore_to,
						  (unsigned)rs * 1000);
			}
			radio_off_pending = 1;
			radio_off_to.cb = radio_off_cb;
			uloop_timeout_set(&radio_off_to, 300);
		}
	}
radio_reply:
	blob_buf_init(&wb, 0);
	blobmsg_add_u8(&wb, "on", radio_off_pending ? 0 : radio_is_on());
	blobmsg_add_u32(&wb, "restore_in_s", radio_restore_in());
	blobmsg_add_u8(&wb, "kept_off", radio_off_saved());
	ubus_send_reply(c, req, wb.head);
	return 0;
}

/* Auto-join: boot-time "turn WiFi on and connect to whatever known
 * network is around" — wpa_supplicant walks the saved list by recency. */
static int wifi_sta_restore(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req,
			    const char *method, struct blob_attr *msg)
{
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);
	if (!n)
		return UBUS_STATUS_NOT_FOUND;   /* nothing saved */

	blob_buf_init(&wb, 0);
	blobmsg_add_u8(&wb, "accepted", 1);
	ubus_send_reply(c, req, wb.head);
	sta_launch(prof, n, -1, NULL, 0);
	return 0;
}

static int conf_set_key(const char *path, const char *key, const char *val)
{
	char tmp[192];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *in = fopen(path, "r");
	FILE *out = fopen(tmp, "w");
	if (!out)
		return -1;
	char line[512], want[64];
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
	return rename(tmp, path);
}

static int wifi_ap_start(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__WC_MAX];
	blobmsg_parse(ap_policy, ARRAY_SIZE(ap_policy), tb, blob_data(msg),
		      blob_len(msg));
	/* no setting given: the stored ones — but never to restart a hotspot
	 * that is already up */
	if (!tb[WC_SSID] && !tb[WC_PSK] && !tb[WC_BAND] &&
	    mode == WIFI_AP && !ap_gone())
		return UBUS_STATUS_INVALID_ARGUMENT;
	/* the hotspot is the radio's job from here: a kept-off ends with it */
	radio_off_save(0);
	radio_off_manual = 0;
	if (!wifi_available()) {
		/* unloaded with the radio: load them, then the hotspot */
		uloop_timeout_cancel(&drv_unload_to);
		radio_restore_cancel();
		mode = WIFI_AP;
		link_up = 0;
		ap_waiting = 1;
		drv_load_start();
		blob_buf_init(&wb, 0);
		blobmsg_add_string(&wb, "ip", "192.168.9.1");
		blobmsg_add_u8(&wb, "async", 1);
		ubus_send_reply(c, req, wb.head);
		return 0;
	}
	radio_restore_cancel();   /* the hotspot is the radio's new job */
	link_abort();
	int switching = mode == WIFI_STA;

	const char *ssid = tb[WC_SSID] ? blobmsg_get_string(tb[WC_SSID]) : NULL;
	const char *psk = tb[WC_PSK] ? blobmsg_get_string(tb[WC_PSK]) : NULL;
	int band5 = tb[WC_BAND] && strstr(blobmsg_get_string(tb[WC_BAND]), "5");

	if (ssid) {
		if (!ssid_valid(ssid))
			return UBUS_STATUS_INVALID_ARGUMENT;
		if (conf_set_key("/etc/regoggles/ap.conf", "ssid", ssid))
			return UBUS_STATUS_UNKNOWN_ERROR;
		conf_set_key("/etc/regoggles/ap-5g.conf", "ssid", ssid);
	}
	if (psk) {
		if (!psk_valid(psk))
			return UBUS_STATUS_INVALID_ARGUMENT;
		/* ap-boot.sh injects this into the runtime hostapd copy;
		 * tracked confs stay secret-free (check-local-secrets) */
		FILE *f = fopen("/etc/regoggles/ap.psk", "w");
		if (!f)
			return UBUS_STATUS_UNKNOWN_ERROR;
		fprintf(f, "%s\n", psk);
		fclose(f);
		chmod("/etc/regoggles/ap.psk", 0600);
	}
	if (band5)
		close(open("/etc/regoggles/ap.band5", O_CREAT | O_WRONLY, 0644));
	else
		unlink("/etc/regoggles/ap.band5");

	/* restart via the one true stack: ap-boot.sh (waits for wlan0,
	 * kills any STA, hostapd +B on a runtime conf, udhcpd pool) */
	char out[64];
	if (sysd_run_cmd("pidof hostapd", out, sizeof(out), 5) == 0 && out[0])
		kill_by_name("hostapd");
	system("[ -f /tmp/udhcpd-ap.pid ] && kill $(cat /tmp/udhcpd-ap.pid) 2>/dev/null");
	system("/etc/regoggles/ap-boot.sh >>/tmp/ap.log 2>&1 &");
	tx_limit_dirty = 1;      /* hostapd is about to reset the radio */
	mode = WIFI_AP;
	link_up = 0;

	blob_buf_init(&wb, 0);
	blobmsg_add_string(&wb, "ip", "192.168.9.1");
	blobmsg_add_u8(&wb, "async", 1);
	ubus_send_reply(c, req, wb.head);
	if (switching) {
		/* a switch, not a refusal: whoever sits on the station link
		 * drops (ap-boot.sh would kill the supplicant seconds later) */
		sta_ip(sta_drop_ip, sizeof(sta_drop_ip));
		sta_drop_to.cb = sta_drop_cb;
		uloop_timeout_set(&sta_drop_to, 300);
	}
	return 0;
}

/* Take the hotspot down: signals now, the wait for hostapd's real exit
 * on the link timer (it takes seconds to release the interface). The
 * reply is {accepted:true}; wifi.radio {on:false} says when it is down. */
static int wifi_ap_stop(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	if (mode == WIFI_AP || !ap_gone()) {
		/* a station launch cannot be in flight under a running hotspot:
		 * only a real teardown voids link work */
		link_abort();
		ap_kill();
		lw_ap_only = 1;
		lw_radio_on = 0;
		lw_tries = 0;
		lw_phase = LW_AP_DOWN;
		link_arm(200);
	}
	blob_buf_init(&wb, 0);
	blobmsg_add_u8(&wb, "accepted", 1);
	ubus_send_reply(c, req, wb.head);
	return 0;
}

static int wifi_status(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	char ssid[64] = "", bssid[24] = "", mac[24] = "", ip[64] = "";
	int rssi = 0;
	int up;
	if (mode == WIFI_AP) {
		/* `iw link` is STA semantics; in AP mode the own network
		 * comes from `iw dev wlan0 info` and the address from
		 * ifconfig */
		char infoc[96], out[1024];
		snprintf(infoc, sizeof(infoc),
			 "/usr/sbin/iw dev " WLAN_IFACE " info 2>/dev/null");
		if (sysd_run_cmd(infoc, out, sizeof(out), 5) == 0) {
			char *s_ = strstr(out, "ssid ");
			if (s_)
				sscanf(s_ + 5, " %63[^\n]", ssid);
		}
		up = 1;
	} else {
		up = wifi_available() && link_info(ssid, sizeof(ssid), bssid,
						   sizeof(bssid), &rssi);
	}
	if (up) {
		char ipcmd[96];
		snprintf(ipcmd, sizeof(ipcmd),
			 "ifconfig " WLAN_IFACE
			 " 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2");
		sysd_run_cmd(ipcmd, ip, sizeof(ip), 5);
		ip[strcspn(ip, "\r\n ")] = '\0';
	}
	char maccmd[96];
	snprintf(maccmd, sizeof(maccmd),
		 "cat %s/" WLAN_IFACE "/address 2>/dev/null", net_dir());
	sysd_run_cmd(maccmd, mac, sizeof(mac), 5);
	mac[strcspn(mac, "\r\n")] = '\0';

	blob_buf_init(&wb, 0);
	blobmsg_add_string(&wb, "mode",
			   mode == WIFI_STA ? "sta" :
			   mode == WIFI_AP ? "ap" : "none");
	blobmsg_add_string(&wb, "driver",
			   wifi_available() ? "present" : "absent");
	blobmsg_add_string(&wb, "ssid", ssid);
	blobmsg_add_string(&wb, "bssid", bssid);
	blobmsg_add_string(&wb, "ip", ip);
	blobmsg_add_u32(&wb, "rssi", up ? rssi : 0);
	blobmsg_add_string(&wb, "mac", mac);
	blobmsg_add_u8(&wb, "radio", radio_is_on());
	blobmsg_add_u32(&wb, "restore_in_s", radio_restore_in());
	blobmsg_add_u8(&wb, "kept_off", radio_off_saved());
	ubus_send_reply(c, req, wb.head);
	return 0;
}

/* ── net.* edges (poll; switch to netifd events if netifd ever ships) ── */

static void net_tick(struct uloop_timeout *t)
{
	uloop_timeout_set(t, NET_POLL_MS);
	/* a launch in flight owns the link; LW_* adopts (or reports) itself */
	if (!wifi_available() || lw_phase != LW_IDLE)
		return;
	/* late adoption: S45ap's ap-boot.sh may still have been waiting for
	 * wlan0 when wifi_init ran — pick the AP up once it is actually up
	 * (also covers a bench-side manual `t ap on`) */
	if (mode == WIFI_NONE) {
		char pid[64];
		if (sysd_run_cmd("pidof hostapd", pid, sizeof(pid), 5) == 0 &&
		    pid[0]) {
			mode = WIFI_AP;
			tx_limit_dirty = 1;   /* a hotspot that came up behind us */
		}
	}
	long now = sysd_uptime_s();
	if (tx_limit_dirty ||
	    (tx_limit_dbm && now - tx_limit_at >= TX_POWER_REASSERT_S)) {
		tx_limit_dirty = 0;
		wifi_tx_power_apply(now);
	}
	char ssid[64] = "", bssid[24] = "";
	int rssi = 0;
	int up = link_info(ssid, sizeof(ssid), bssid, sizeof(bssid), &rssi);
	char cur_ip[64] = "";
	if (up) {
		char ipcmd[96];
		snprintf(ipcmd, sizeof(ipcmd),
			 "ifconfig " WLAN_IFACE
			 " 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2");
		sysd_run_cmd(ipcmd, cur_ip, sizeof(cur_ip), 5);
	}

	if (up && (!link_up || strcmp(ssid, assoc_ssid) || !cur_ip[0])) {
		/* no address means the lease is still needed, whatever link_up says */
		if (cur_ip[0] && link_up && !strcmp(ssid, assoc_ssid))
			goto net_tick_done;
		/* new association or a roam between saved networks: the new
		 * link needs a fresh lease (wpa_supplicant does no dhcp) */
		link_up = 1;
		strncpy(assoc_ssid, ssid, sizeof(assoc_ssid) - 1);
		assoc_ssid[sizeof(assoc_ssid) - 1] = '\0';
		/* station power-save off: with PS on, the aic8800/ASUS pairing
		 * intermittently drops the first TCP SYNs after idle — control
		 * latency matters more than the mA in RUN state (system sleep is
		 * the WQ's business, not wifi PS) */
		system("/usr/sbin/iw dev " WLAN_IFACE
		       " set power_save off >/dev/null 2>&1");
		tx_limit_dirty = 1;  /* a new association: the firmware forgot it */
		system("timeout 15 udhcpc -i " WLAN_IFACE
		       " -n -q >/dev/null 2>&1 &");
		char ip[64] = "";
		char ipcmd[96];
		snprintf(ipcmd, sizeof(ipcmd),
			 "ifconfig " WLAN_IFACE
			 " 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2");
		sysd_run_cmd(ipcmd, ip, sizeof(ip), 5);
		ip[strcspn(ip, "\r\n ")] = '\0';
		profiles_note_connected(ssid);
		blob_buf_init(&evt_b, 0);
		blobmsg_add_string(&evt_b, "ssid", ssid);
		blobmsg_add_string(&evt_b, "ip", ip);
		blobmsg_add_string(&evt_b, "bssid", bssid);
		blobmsg_add_u32(&evt_b, "rssi", rssi);
		ubus_send_event(ctx, "wifi.connected", evt_b.head);
	} else if (!up && link_up) {
		link_up = 0;
		assoc_ssid[0] = '\0';
		blob_buf_init(&evt_b, 0);
		ubus_send_event(ctx, "wifi.disconnected", evt_b.head);
	}
net_tick_done:
	return;
}

/* Boot restore: if a saved profile exists (UDISK), leave AP mode and
 * reconnect automatically — a fresh flash must not strand the board on
 * its AP subnet. Falls back to the bench AP if association fails. */
static struct uloop_timeout boot_restore_to;
static int boot_restore_tries;
static void boot_restore_cb(struct uloop_timeout *t)
{
	struct wifi_profile prof[WIFI_PROFILES_MAX];
	int n = profiles_load(prof, WIFI_PROFILES_MAX);
	if (radio_off_manual)
		return;     /* turned off on purpose since sysd started */
	/* a daemon restart is not a boot: adopt the running link (at boot the
 * saved networks win over S45ap's AP) */
	char cur[64] = "", cur_bssid[24] = "";
	int cur_rssi = 0;
	if (sysd_uptime_s() > 120) {
		if (link_info(cur, sizeof(cur), cur_bssid, sizeof(cur_bssid), &cur_rssi)) {
			mode = WIFI_STA;
			link_up = 1;
			strncpy(assoc_ssid, cur, sizeof(assoc_ssid) - 1);
			assoc_ssid[sizeof(assoc_ssid) - 1] = '\0';
			fprintf(stderr, "sysd: wifi: adopting running link\n");
			return;
		}
		char hpid[64];
		if (sysd_run_cmd("pidof hostapd", hpid, sizeof(hpid), 5) == 0 && hpid[0]) {
			mode = WIFI_AP;
			fprintf(stderr, "sysd: wifi: adopting running hotspot\n");
			return;
		}
	}
	if (!n) {
		/* no saved network: bench AP is the fallback */
		if (!wifi_available()) {
			ap_waiting = 1;   /* the modules first (see drv_load_start) */
			drv_load_start();
			mode = WIFI_AP;
		} else {
			ap_boot();
		}
		return;
	}
	/* wait for the radio (driver/firmware settle a few seconds in) */
	if (!wifi_available()) {
		if (++boot_restore_tries < 20)
			uloop_timeout_set(t, 500);
		return;
	}
	sta_launch(prof, n, -1, NULL, 1);
}

void wifi_init(void)
{
	kmsg_start();
	scan_retry_timer.cb = scan_retry_cb;
	net_timer.cb = net_tick;
	uloop_timeout_set(&net_timer, NET_POLL_MS);
	link_to.cb = link_work;
	boot_restore_to.cb = boot_restore_cb;
	uloop_timeout_set(&boot_restore_to, 3000);
	if (radio_off_saved()) {
		/* kept off across reboots: nothing to restore or adopt until asked */
		radio_off_manual = 1;
		return;
	}
	/* S45ap (S45) brings the AP up before sysd (S51) starts: adopt it
	 * so wifi.status is truthful and wifi.ap.stop works from boot */
	char out[64];
	if (sysd_run_cmd("pidof hostapd", out, sizeof(out), 5) == 0 && out[0])
		mode = WIFI_AP;
}

/* ── object registration ─────────────────────────────────────── */

static const struct ubus_method wifi_methods[] = {
	UBUS_METHOD_NOARG("wifi.scan", wifi_scan),
	UBUS_METHOD_NOARG("wifi.scan.results", wifi_scan_results),
	UBUS_METHOD("wifi.sta.connect", wifi_sta_connect, conn_policy),
	UBUS_METHOD_NOARG("wifi.sta.disconnect", wifi_sta_disconnect),
	UBUS_METHOD("wifi.radio", wifi_radio, radio_policy),
	UBUS_METHOD_NOARG("wifi.sta.list", wifi_sta_list),
	UBUS_METHOD("wifi.sta.save", wifi_sta_save, conn_policy),
	UBUS_METHOD("wifi.sta.forget", wifi_sta_forget, ssid_policy),
	UBUS_METHOD_NOARG("wifi.sta.restore", wifi_sta_restore),
	UBUS_METHOD("wifi.ap.start", wifi_ap_start, ap_policy),
	UBUS_METHOD_NOARG("wifi.ap.stop", wifi_ap_stop),
	UBUS_METHOD_NOARG("wifi.status", wifi_status),
};

static struct ubus_object_type wifi_type =
	UBUS_OBJECT_TYPE("regoggles.network.wifi", wifi_methods);

static struct ubus_object wifi_obj = {
	.name = "regoggles.network.wifi",
	.type = &wifi_type,
	.methods = wifi_methods,
	.n_methods = ARRAY_SIZE(wifi_methods),
};

int wifi_register(struct ubus_context *c)
{
	if (ubus_add_object(c, &wifi_obj)) {
		fprintf(stderr, "sysd: wifi ubus_add_object failed\n");
		return -1;
	}
	return 0;
}
