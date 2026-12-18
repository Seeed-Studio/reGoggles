/* modules.c — the WQ7036 companion's extension slots (regoggles.system:
 * sys.modules, sys.module.power; events sys.module.1 / sys.module.2 and
 * audio.arbitration).
 *
 * The companion detects, powers and reports the two module slots (DET pin +
 * TPS22950 switch each): a MODULE system event {slot_id, status, flags}
 * arrives on every insertion, removal or power change. The driver caches it
 * and sysfs_notify()s "modules"; a read of that file is the live
 * EXT_MODULE_QUERY (CTRL 0x0F). This module keeps a poll on the file and
 * turns every change into a ubus event per slot, so pages render from
 * events instead of polling (api-conventions 状态复制). The speaker
 * arbitration (phone music vs V881 playback) rides the same mechanism:
 * AUDIO event {source, state} -> "audio_arb" -> audio.arbitration.
 *
 * status: 0=absent 1=present_off 2=present_on 3=gpio_fault; flags bit0
 * power_requested bit1 v881_gate_ready bit2 manual_override. Power control
 * (CTRL 0x15) is off / on / auto (auto = the WQ powers what is inserted).
 *
 * The devices on a slot lose their configuration when the slot is unpowered
 * and their kernel drivers probe once at boot, so sysd re-probes them with
 * the slot: bound exactly while the slot is powered (i2c driver bind/unbind),
 * which is what makes a plugged module usable without a reboot. */
#define _GNU_SOURCE
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <poll.h>
#include <pthread.h>

#include "sysd.h"

#define WQ_DRV_DIR "/sys/bus/serial/drivers/wq7036"
#define WQ_CTL_DEV "/dev/wq_ctl"
#define WQ_CTRL_EXT_MODULE_QUERY	0x0F
#define WQ_CTRL_EXT_MODULE_POWER_SET	0x15
#define WQ_OK				0x00
#define WQ_ERR_PARAM			0x01
#define WQ_ERR_NOT_SUPPORT		0x02
#define WQ_ERR_BUSY			0x03
#define WQ_ERR_TIMEOUT			0x04
#define WQ_ERR_STATE			0x05

static struct blob_buf b;

/* path of the driver's <attr> under the bound serdev; "" when there is none */
static void drv_path(char *out, size_t len, const char *attr)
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
		snprintf(p, sizeof(p), "%s/%s/%s", WQ_DRV_DIR, ent->d_name, attr);
		if (access(p, F_OK) == 0) {
			snprintf(out, len, "%s", p);
			break;
		}
	}
	closedir(d);
}

/* the kernel devices sitting on each slot (DT i2c device names) */
struct slot_dev {
	const char *driver, *dev;
	int tries;              /* bind attempts 200 ms apart after the rail rises */
};
/* Slot 1 powers the module IMU (0x6a) only: the body IMU (0x6b) is on an
 * always-on rail (bench 12-08: it answers with slot 1 off), so it is never
 * unbound. IIO devices take the lowest free index at probe: the module IMU
 * comes back as iio:device1, its index from boot; sensord resolves the
 * devices by I2C address anyway, so a shift never swaps identities. A bind
 * right after the rail rises can fail while the chip is still initialising:
 * it is retried and judged by the link.
 * Slot 2 (ToF) is left alone on purpose: the sensor driver re-inits the chip at
 * every stream-on, and unbinding a sensor subdev leaves the sunxi vin pipeline
 * without its sensor (vin_pipeline_try_format WARN, S_FMT fails for good).
 * What a ToF needs from here is the opposite: its sensor is probed once at boot,
 * so a module that was absent or unpowered then is registered late when the
 * slot comes up (tof_register). */
static const struct slot_dev slot_devs[2][3] = {
	{ {"lsm6dsv", "2-006a", 10}, {NULL, NULL, 0}, {NULL, NULL, 0} },
	{ {NULL, NULL, 0}, {NULL, NULL, 0}, {NULL, NULL, 0} },   /* 2: ToF (stream-on re-inits) */
};

/* the driver's device link exists exactly while the device is bound */
static int dev_bound(const struct slot_dev *d)
{
	char p[96];

	snprintf(p, sizeof(p), "/sys/bus/i2c/drivers/%s/%s", d->driver, d->dev);
	return access(p, F_OK) == 0;
}

static void dev_bind(const struct slot_dev *d, int bind)
{
	char p[96];
	FILE *f;

	snprintf(p, sizeof(p), "/sys/bus/i2c/drivers/%s/%s", d->driver, bind ? "bind" : "unbind");
	f = fopen(p, "w");
	if (!f) {
		fprintf(stderr, "sysd: modules: %s: %s\n", p, strerror(errno));
		return;
	}
	fputs(d->dev, f);
	fclose(f);
}

/* bind/unbind the slot's devices to follow its power; a bind right after
 * the rail rises can fail while the chip is still initialising (its probe
 * reads WHO_AM_I), so it is retried and judged by the link */
static void slot_drivers_apply(int slot, int powered)
{
	for (const struct slot_dev *d = slot_devs[slot - 1]; d->driver; d++) {
		int tries;

		for (tries = 0; tries < d->tries; tries++) {
			if (dev_bound(d) == powered)
				break;
			dev_bind(d, powered);
			if (dev_bound(d) == powered || !powered)
				break;
			usleep(200 * 1000);
		}
		if (dev_bound(d) != powered)
			fprintf(stderr, "sysd: modules: %s did not %s on slot %d\n", d->dev,
				powered ? "answer" : "go away", slot);
	}
}

/* The IO extension module (SAMD21 @21 on TWI1: 8 GPIO / 4 PWM / 4 ADC)
 * takes slot 2, and the ToF's seat is on its board; a ToF module alone
 * fits the same slot. The DET line says something is seated, not what —
 * so on every slot-2 power edge the module's ID register is asked first
 * (it answers at once or not at all) and the bridge is bound while it
 * answers; the ToF is asked for after that (tof_register). Power down or
 * removal unbinds the bridge. */
static const struct slot_dev io_module = {"samd21-bridge", "1-0021", 1};

static int io_module_seated(void)
{
	return dev_bound(&io_module);
}

static int samd21_answers(void)
{
	/* register address + repeated-start read in ONE transfer, as the driver
	 * does it: a bare read after a stop is not answered (bench 12-07) */
	unsigned char reg = 0x00, id = 0;
	struct i2c_msg msgs[2] = {
		{ .addr = 0x21, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = 0x21, .flags = I2C_M_RD, .len = 1, .buf = &id },
	};
	struct i2c_rdwr_ioctl_data x = { .msgs = msgs, .nmsgs = 2 };
	int fd, ok = 0;

	fd = open("/dev/i2c-1", O_RDWR);
	if (fd < 0)
		return 0;
	ok = ioctl(fd, I2C_RDWR, &x) == 2 && id == 0x21;
	close(fd);
	return ok;
}

static void io_module_edge(int powered)
{
	if (!powered) {
		if (io_module_seated()) {
			dev_bind(&io_module, 0);
			fprintf(stderr, "sysd: modules: IO extension module (SAMD21) gone, bridge unbound\n");
		}
		return;
	}
	/* one probe per edge (the edge runs 200 ms after the rail, the SAMD21
	 * boots faster): an absent module costs exactly those three TWI error
	 * lines; only a module that answers but fails to bind is retried */
	for (int i = 0; i < 5; i++) {
		if (!samd21_answers())
			return;
		dev_bind(&io_module, 1);
		if (dev_bound(&io_module)) {
			fprintf(stderr, "sysd: modules: IO extension module (SAMD21) seated, bridge bound\n");
			return;
		}
		usleep(300 * 1000);
	}
}

/* The vin driver registers a sensor late on request: its sysfs file lists
 * one sensor list per line ("<list>: <sensor> <video nodes>"), and writing a
 * list probes it again and adds the video nodes of the vincs that wait for it.
 * List 1 is the external camera (behind the PY32 I2C bridge 1-0011 on slot 1);
 * list 2 is the ToF on slot 2. */
#define VIN_SENSOR_REGISTER "/sys/bus/platform/devices/5800800.vind/sensor_register"
#define CAM1_LIST_LINE "1: "
#define TOF_LIST_LINE "2: "

static const struct slot_dev py32_bridge = {"py32-i2c-bridge", "1-0011", 1};

static int sensor_registered(const char *prefix)
{
	char line[96];
	FILE *f = fopen(VIN_SENSOR_REGISTER, "r");
	int ok = 0;

	if (!f)
		return 0;
	while (!ok && fgets(line, sizeof(line), f))
		ok = !strncmp(line, prefix, strlen(prefix)) &&
		     strstr(line, "video");
	fclose(f);
	return ok;
}

int modules_cam1_registered(void)
{
	return sensor_registered(CAM1_LIST_LINE);
}

int modules_tof_registered(void)
{
	return sensor_registered(TOF_LIST_LINE);
}

static void cam1_register(void)
{
	static const int wait_ms[] = {200, 500, 1500, 3000, 0};
	size_t i, n = sizeof(wait_ms) / sizeof(wait_ms[0]);

	for (i = 0; i < n; i++) {
		int fd;

		usleep(wait_ms[i] * 1000);
		if (!dev_bound(&py32_bridge))
			dev_bind(&py32_bridge, 1);
		if (modules_cam1_registered()) {
			fprintf(stderr, "sysd: modules: camera-1 registered\n");
			return;
		}
		if (i == n - 1 || !dev_bound(&py32_bridge))
			continue;
		fd = open(VIN_SENSOR_REGISTER, O_WRONLY | O_CLOEXEC);
		if (fd < 0)
			return;
		if (write(fd, "1\n", 2) < 0 && errno != ENODEV)
			fprintf(stderr, "sysd: modules: camera-1 register: %s\n", strerror(errno));
		close(fd);
	}
	fprintf(stderr, "sysd: modules: camera-1 not registered (no sensor answered on slot 1)\n");
}

static void *cam1_register_thread(void *arg)
{
	(void)arg;
	cam1_register();
	return NULL;
}

static void cam1_register_async(void)
{
	pthread_t th;

	if (pthread_create(&th, NULL, cam1_register_thread, NULL) == 0)
		pthread_detach(th);
}

/* Register the ToF now that its slot is powered: the chip needs a moment
 * after the rail, and a write reports ENODEV while no sensor answers. */
static void tof_register(void)
{
	static const int wait_ms[] = {200, 500, 1500, 3000, 0};
	size_t i, n = sizeof(wait_ms) / sizeof(wait_ms[0]);

	for (i = 0; i < n; i++) {
		int fd;

		usleep(wait_ms[i] * 1000);
		if (modules_tof_registered()) {
			fprintf(stderr, "sysd: modules: ToF registered\n");
			return;
		}
		if (i == n - 1)
			break;
		fd = open(VIN_SENSOR_REGISTER, O_WRONLY | O_CLOEXEC);
		if (fd < 0)
			return;
		if (write(fd, "2\n", 2) < 0 && errno != ENODEV)
			fprintf(stderr, "sysd: modules: ToF register: %s\n", strerror(errno));
		close(fd);
	}
	fprintf(stderr, "sysd: modules: ToF not registered (no sensor answered on slot 2)\n");
}

/* off the poll thread: the retries must not hold back the slot events */
static void *tof_register_thread(void *arg)
{
	(void)arg;
	tof_register();
	return NULL;
}

static void tof_register_async(void)
{
	pthread_t th;

	if (pthread_create(&th, NULL, tof_register_thread, NULL) == 0)
		pthread_detach(th);
}

static const char *status_name(unsigned s)
{
	static const char *names[] = {"absent", "present_off", "present_on", "gpio_fault"};

	return s < 4 ? names[s] : "unknown";
}

/* name = the key (a reply's "slot") or NULL inside the slots array */
static void add_slot(const char *name, int slot, unsigned status, unsigned flags)
{
	void *w = blobmsg_open_table(&b, name);

	blobmsg_add_u32(&b, "id", slot);
	blobmsg_add_string(&b, "status", status_name(status));
	blobmsg_add_u8(&b, "power", (flags & 0x01) != 0);
	blobmsg_add_u8(&b, "gate_ready", (flags & 0x02) != 0);
	blobmsg_add_u8(&b, "manual", (flags & 0x04) != 0);
	blobmsg_close_table(&b, w);
}

/* the driver's "modules" line, read through an open fd */
struct slots {
	unsigned status[2], flags[2], events;
};

static int slots_read(int fd, struct slots *s)
{
	char line[160];
	unsigned st[2] = {0, 0}, fl[2] = {0, 0}, ev = 0;
	ssize_t n;

	if (fd < 0 || lseek(fd, 0, SEEK_SET) < 0)
		return -1;
	n = read(fd, line, sizeof(line) - 1);
	if (n <= 0)
		return -1;
	line[n] = '\0';
	if (sscanf(line, "count=%*u slot1=%u flags1=0x%x slot2=%u flags2=0x%x events=%u",
		   &st[0], &fl[0], &st[1], &fl[1], &ev) != 5)
		return -1;
	s->status[0] = st[0];
	s->flags[0] = fl[0];
	s->status[1] = st[1];
	s->flags[1] = fl[1];
	s->events = ev;
	return 0;
}

/* one live query: open, read (a UART round trip), close */
static int slots_query(struct slots *s)
{
	char p[320];
	int fd, rc;

	drv_path(p, sizeof(p), "modules");
	if (!p[0])
		return -1;
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	rc = slots_read(fd, s);
	close(fd);
	return rc;
}

/* sys.modules: both slots as the companion reports them right now */
/* the camera-2 bridge chip's unique ID (driver sysfs, firmware 0x53 on);
 * NULL without a module, without the attribute or on older firmware */
const char *sysd_py32_chip_id(void)
{
	static char id[32];

	sysd_read_line("/sys/bus/i2c/devices/1-0011/chip_id", id, sizeof(id), "");
	return id[0] ? id : NULL;
}

int sys_modules(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct slots s;

	if (slots_query(&s))
		return UBUS_STATUS_CONNECTION_FAILED;
	blob_buf_init(&b, 0);
	void *w = blobmsg_open_array(&b, "slots");

	add_slot(NULL, 1, s.status[0], s.flags[0]);
	add_slot(NULL, 2, s.status[1], s.flags[1]);
	blobmsg_close_array(&b, w);
	blobmsg_add_u32(&b, "events", s.events);
	return ubus_send_reply(c, req, b.head);
}

/* ---------- /dev/wq_ctl: CTRL passthrough (same contract as bt.c) ---------- */
static int ctl_fd = -1;

static int wq_ctl(uint8_t cmd, const void *payload, uint8_t plen, void *body,
		  uint8_t *body_len)
{
	uint8_t req[1 + 8], rep[1 + 32];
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

enum { MP_SLOT, MP_ACTION, __MP_MAX };
const struct blobmsg_policy mp_policy[2] = {
	[MP_SLOT] = { .name = "slot", .type = BLOBMSG_TYPE_INT32 },
	[MP_ACTION] = { .name = "action", .type = BLOBMSG_TYPE_STRING },
};

/* sys.module.power {slot: 1|2, action: "off" | "on" | "auto"}: manual power
 * over a slot (auto hands it back to the WQ: powered while inserted). An
 * empty slot cannot be forced on (the WQ refuses: 409). Reply: the slot. */
int sys_module_power(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__MP_MAX];
	static const char *acts[] = {"auto", "on", "off"};
	const char *a;
	uint8_t pl[2], body[3];
	uint8_t len = sizeof(body);
	int slot, act = -1, rc;

	blobmsg_parse(mp_policy, __MP_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[MP_SLOT] || !tb[MP_ACTION] ||
	    blobmsg_type(tb[MP_SLOT]) != BLOBMSG_TYPE_INT32)
		return UBUS_STATUS_INVALID_ARGUMENT;
	slot = (int32_t)blobmsg_get_u32(tb[MP_SLOT]);
	a = blobmsg_get_string(tb[MP_ACTION]);
	if (slot < 1 || slot > 2)
		return UBUS_STATUS_INVALID_ARGUMENT;
	for (int i = 0; i < 3; i++)
		if (!strcmp(a, acts[i]))
			act = i;
	if (act < 0)
		return UBUS_STATUS_INVALID_ARGUMENT;
	pl[0] = (uint8_t)slot;
	pl[1] = (uint8_t)act;
	rc = wq_ctl(WQ_CTRL_EXT_MODULE_POWER_SET, pl, 2, body, &len);
	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	if (len >= 3)
		add_slot("slot", body[0], body[1], body[2]);
	else
		add_slot("slot", slot, 0, 0);
	return ubus_send_reply(c, req, b.head);
}

/* ---------- events ----------
 *
 * sysfs attributes are always "readable" to epoll, so edge-triggered uloop
 * fires once and never again; a plain poll(POLLPRI) thread is the intended
 * sysfs_notify consumer. It reads the new state and hands it to the uloop
 * thread over a pipe: ubus is only touched from the uloop thread. */
struct slot_msg {
	unsigned status[2], flags[2], events;
	unsigned slots_ok;                 /* status[] is a real reading this time */
	unsigned src, state, arb_events;   /* audio arbitration, src 0 = none */
};

static int wake_r = -1, wake_w = -1;
static struct slots ev_slots;
static int ev_slots_powered[2];      /* last power state the drivers were set for */
static unsigned arb_src = 0xFF, arb_state = 0xFF;

static void module_emit(int slot, unsigned status, unsigned flags, unsigned events)
{
	char name[16];

	blob_buf_init(&evt_b, 0);
	blobmsg_add_u32(&evt_b, "slot", slot);
	blobmsg_add_string(&evt_b, "status", status_name(status));
	blobmsg_add_u8(&evt_b, "power", (flags & 0x01) != 0);
	blobmsg_add_u8(&evt_b, "gate_ready", (flags & 0x02) != 0);
	blobmsg_add_u8(&evt_b, "manual", (flags & 0x04) != 0);
	blobmsg_add_u32(&evt_b, "events", events);
	snprintf(name, sizeof(name), "sys.module.%d", slot);
	ubus_send_event(ctx, name, evt_b.head);
}

static void arb_emit(unsigned src, unsigned state, unsigned events)
{
	static const char *srcs[] = {"a2dp", "bridge"};
	static const char *states[] = {"stopped", "playing", "paused"};

	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "source", src - 1 < 2 ? srcs[src - 1] : "unknown");
	blobmsg_add_string(&evt_b, "state", state < 3 ? states[state] : "unknown");
	blobmsg_add_u32(&evt_b, "events", events);
	ubus_send_event(ctx, "audio.arbitration", evt_b.head);
}

/* uloop thread: what the poll thread saw */
static void wake_cb(struct uloop_fd *u, unsigned events)
{
	struct slot_msg m;
	ssize_t n;

	(void)u;
	(void)events;
	while ((n = read(wake_r, &m, sizeof(m))) == (ssize_t)sizeof(m)) {
		/* a wake-up for the audio arbitration alone carries no slot
		 * reading (zeros): emitting it told every listener "absent" */
		for (int i = 0; m.slots_ok && i < 2; i++)
			if (m.status[i] != ev_slots.status[i] || m.flags[i] != ev_slots.flags[i]) {
				ev_slots.status[i] = m.status[i];
				ev_slots.flags[i] = m.flags[i];
				module_emit(i + 1, m.status[i], m.flags[i], m.events);
			}
		if (m.src && (m.src != arb_src || m.state != arb_state)) {
			arb_src = m.src;
			arb_state = m.state;
			arb_emit(m.src, m.state, m.arb_events);
		}
	}
}

static struct uloop_fd wake_fd = { .cb = wake_cb };

static void *poll_thread(void *arg)
{
	struct pollfd pf[2];
	int mod_fd = -1, arb_fd = -1;
	char p[320], line[64];

	(void)arg;
	drv_path(p, sizeof(p), "modules");
	if (p[0])
		mod_fd = open(p, O_RDONLY | O_CLOEXEC);
	drv_path(p, sizeof(p), "audio_arb");
	if (p[0])
		arb_fd = open(p, O_RDONLY | O_CLOEXEC);
	if (mod_fd < 0 && arb_fd < 0)
		return NULL;
	pf[0].fd = mod_fd;
	pf[0].events = POLLPRI;
	pf[1].fd = arb_fd;
	pf[1].events = POLLPRI;
	for (;;) {
		struct slots s;
		struct slot_msg m;
		unsigned src, st, ev;
		ssize_t n;

		if (poll(pf, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		memset(&m, 0, sizeof(m));
		if (pf[0].revents && slots_read(mod_fd, &s) == 0) {
			memcpy(m.status, s.status, sizeof(m.status));
			memcpy(m.flags, s.flags, sizeof(m.flags));
			m.events = s.events;
			m.slots_ok = 1;
			/* the drivers follow the slot's power: a module plugged (or powered)
			 * is probed again, 200 ms after the rail came up */
			for (int i = 0; i < 2; i++) {
				int powered = s.status[i] == 2;

				if (powered != ev_slots_powered[i]) {
					if (powered)
						usleep(200 * 1000);
					slot_drivers_apply(i + 1, powered);
					if (i == 0 && powered && !modules_cam1_registered())
						cam1_register_async();
					if (i == 1) {
						io_module_edge(powered);
						/* the IO module first, then the ToF:
						 * its seat is on the module's board */
						if (powered && !modules_tof_registered())
							tof_register_async();
					}
					ev_slots_powered[i] = powered;
				}
			}
		}
		if (pf[1].revents && lseek(arb_fd, 0, SEEK_SET) >= 0 &&
		    (n = read(arb_fd, line, sizeof(line) - 1)) > 0) {
			line[n] = '\0';
			if (sscanf(line, "src=%u state=%u events=%u", &src, &st, &ev) == 3) {
				m.src = src ? src : 0xFF;
				m.state = st;
				m.arb_events = ev;
			}
		}
		if (write(wake_w, &m, sizeof(m)) < 0)
			break;
	}
	return NULL;
}

/* the slot state for sys.peripherals: a live query (one CTRL 0x0F round
 * trip, the call is user-driven); the last known state when it fails */
void modules_cached(unsigned st[2], unsigned fl[2])
{
	struct slots s;

	if (slots_query(&s))
		s = ev_slots;
	st[0] = s.status[0];
	fl[0] = s.flags[0];
	st[1] = s.status[1];
	fl[1] = s.flags[1];
}

int modules_init(void)
{
	pthread_t th;
	int fds[2];

	if (pipe(fds))
		return 0;
	wake_r = fds[0];
	wake_w = fds[1];
	/* seed the last state (the first event after boot already passed); a slot
	 * powered right now but probed while it was off at boot gets its bind here
	 * (binding an already-bound device is a harmless failure) */
	if (slots_query(&ev_slots))
		fprintf(stderr, "sysd: modules: no WQ extension-slot sysfs\n");
	for (int i = 0; i < 2; i++) {
		ev_slots_powered[i] = ev_slots.status[i] == 2;
		if (ev_slots_powered[i])
			slot_drivers_apply(i + 1, 1);
	}
	io_module_edge(ev_slots_powered[1]);
	/* powered while no sysd was watching (boot, restart) */
	if (ev_slots_powered[0] && !modules_cam1_registered())
		cam1_register_async();
	if (ev_slots_powered[1] && !modules_tof_registered())
		tof_register_async();
	wake_fd.fd = wake_r;
	uloop_fd_add(&wake_fd, ULOOP_READ);
	if (pthread_create(&th, NULL, poll_thread, NULL))
		fprintf(stderr, "sysd: modules: poll thread failed\n");
	else
		pthread_detach(th);
	return 0;
}
