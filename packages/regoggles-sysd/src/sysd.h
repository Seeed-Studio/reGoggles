/* sysd — shared plumbing across the service modules.
 * Contract: docs/api/ (regoggles.system +
 * regoggles.network.wifi). */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

extern struct ubus_context *ctx;
extern struct blob_buf evt_b;   /* event payloads (health.c, wifi.c) */

void sysd_read_line(const char *path, char *out, size_t len,
		    const char *fallback);
void sysd_device_serial(char *out, size_t len);
void sysd_time_iso(char *out, size_t len);   /* wall clock, UTC */
int sysd_zone_temp(const char *needle);
int sysd_zone_temp_ex(const char *needle, int *found);   /* found: the zone exists */
/* the wall clock was restored from the anchor (or set since) */
int sysd_clock_valid(void);

/* Run `cmd`, capture stdout (first len-1 bytes), hard-kill the process
 * group after timeout_s. Returns exit status, -2 on timeout. */
int sysd_run_cmd(const char *cmd, char *out, size_t len, int timeout_s);
/* seconds since boot (the daemon-restart gate: see clock_anchor_load) */
long sysd_uptime_s(void);

/* sysd.c: KEY=value out of an env-style file; the A/B slot being run */
void env_key(const char *path, const char *key, char *out, size_t len,
	     const char *fallback);
const char *active_slot(void);

/* versions.c: sys.versions — image, packages (opkg), running services,
 * kernel modules; one `consistent` verdict */
int sys_versions(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg);
/* versions.c: sys.versions.repair — the image's files back for the inconsistent items */
extern const struct blobmsg_policy sys_versions_repair_policy[2];
int sys_versions_repair(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg);

/* bt.c: the companion's firmware identity, one /dev/wq_ctl round trip;
 * 0 with *proto (major*100+minor) and *fw (YYYYMMDDNN), -1 when it does
 * not answer */
int sysd_companion_fw(unsigned *proto, unsigned *fw);
/* bt.c: the companion chip's unique ID, 16 hex digits (NULL on a companion
 * firmware without the query); answered from a cache after the first ask */
const char *sysd_companion_chip_id(void);
const char *sysd_py32_chip_id(void);

/* wifi.c: for sys.info's wifi_state field. */
const char *sysd_wifi_state(void);
/* wifi.c: the saved-network store (factory reset erases it). */
const char *sysd_wifi_store(void);

int wifi_register(struct ubus_context *c);
void wifi_init(void);

/* bt.c: regoggles.bt (pairing window on the WQ companion) */
int bt_register(struct ubus_context *c);
void bt_companion_factory_reset(void);
int bt_companion_reset(void);
/* modules.c: the companion's extension slots (sys.modules / sys.module.power /
 * sys.module.N + audio.arbitration events) */
int sys_modules(struct ubus_context *c, struct ubus_object *obj,
		struct ubus_request_data *req, const char *method, struct blob_attr *msg);
int sys_module_power(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method, struct blob_attr *msg);
extern const struct blobmsg_policy mp_policy[2];

/* usbmode.c: the USB gadget — the NCM network with adb next to it, adb
 * switched off by the /etc/regoggles/usb-noadb marker;
 * sys.usb.mode {adb?, ip?, host_ip?} —
 * the two addresses live in /etc/regoggles/usb-net.conf */
#define __USBMODE_POLICY_MAX 3
extern const struct blobmsg_policy usbmode_policy[__USBMODE_POLICY_MAX];
int sys_usb_mode(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg);
int modules_init(void);
void modules_cached(unsigned st[2], unsigned fl[2]);
/* the vin driver has the sensor registered (video node exists) */
int modules_cam1_registered(void);
int modules_tof_registered(void);

/* mdns.c: responder (runs in sysd's uloop) + one-shot peer browse.
 * The TXT answer carries model/fw/slot/ip (fast path: no SRV/A join
 * needed to reach the device). */
void mdns_init(void);
void mdns_announce(void);   /* unsolicited announce now (the name changed) */
struct browse_row {
	char instance[80], ip[16], host[128];
	char model[40], fw[40], slot[16];
	int port;
};
int mdns_browse(const char *iface, int timeout_s,
		struct browse_row *rows, int max);

/* health.c: the ok/warn/crit machine (cpu_temp, cpu, mem). */
void health_init(void);
int sysd_health(struct ubus_context *c, struct ubus_object *obj,
		struct ubus_request_data *req, const char *method,
		struct blob_attr *msg);
int sysd_health_warn_c(void);
int sysd_health_crit_c(void);

/* thermal.c: the over-temperature policy — levels 0 ok, 1 limited,
 * 2 no_stream, 3 no_capture, 4 shutdown on the cpu zone; sys.thermal
 * (status), sys.thermal.set, the sys.thermal event,
 * /mnt/UDISK/regoggles-thermal.log and the kernel's trips. */
#define THERMAL_SET_ARGS 11
extern const struct blobmsg_policy thermal_set_policy[THERMAL_SET_ARGS];
void thermal_init(void);
int thermal_level(void);
void thermal_shutdown_record(int temp);
void sysd_poweroff_schedule(const char *reason, int delay_ms, int temp_c);
void sysd_poweroff_cancel(void);
int thermal_c(int lvl);          /* the threshold of level 1..4, °C */
void thermal_logf(const char *fmt, ...);
int sysd_thermal(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg);
int sysd_thermal_set(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg);
/* wifi.c: the TX-power limit the thermal policy asks for, whole dBm;
 * 0 = the radio's own setting */
void wifi_tx_power_limit(int dbm);

/* devname.c: the device name — the mDNS instance name and the hostname
 * follow it; /etc/regoggles/device.name holds the custom one, without
 * it reGoggles-<first 8 of the serial>.
 * sys.name — {name, custom, hostname}; sys.name.set {name} — "" = default */
extern const struct blobmsg_policy devname_policy[1];
void devname_init(void);
const char *sysd_device_name(void);
int sysd_name_get(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg);
int sysd_name_set(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg);

/* streamcap.c: the stream height caps for clients not on the USB cable —
 * sys.stream {dual_max_h, single_max_h, custom}, sys.stream.set
 * {dual_max_h?, single_max_h?} (0 = no cap; defaults 720 / 0),
 * /etc/regoggles/stream.conf; the sys.stream event */
extern const struct blobmsg_policy stream_policy[2];
void streamcap_init(void);
int sysd_wifi_max_h(void);
int sysd_stream_get(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg);
int sysd_stream_set(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg);

/* led.c: indicator patterns and persisted brightness config (/etc/regoggles/led.conf) */
extern const struct blobmsg_policy led_policy[3];
extern const struct blobmsg_policy led_config_policy[2];
void led_init(void);
void led_set_thermal(int level);
void led_set_bt_pairing(int open);
void led_set_factory_reset(int on);
void led_set_shutdown(void);
int sysd_led_list(struct ubus_context *c, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg);
int sysd_led_set(struct ubus_context *c, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg);
int sysd_led_config(struct ubus_context *c, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg);
