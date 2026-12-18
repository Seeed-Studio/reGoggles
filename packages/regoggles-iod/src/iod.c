/* iod — reGoggles IO extension module service.
 *
 * Registers ubus object regoggles.io for the SAMD21 IO module (slot 2):
 * 8 GPIO, 4 PWM, 4 ADC and the downstream I2C bus the module forwards to
 * J9. Everything goes through the interfaces the samd21-bridge kernel
 * driver already exports (gpiochip / pwmchip / iio / a second i2c
 * adapter), never the raw register protocol: the driver owns the module's
 * register shadows (GPIO_DIR / GPIO_OUT), so a second writer on TWI1 would
 * desynchronise them.
 *
 *   io.status            identity + GPIO/PWM snapshot (module absent: present=false)
 *   io.gpio.get          {dir, in}
 *   io.gpio.set          {line?, value?, dir?, out?}
 *   io.pwm.get           {duty:[4], enabled:[4]}
 *   io.pwm.set           {idx?, duty}  (idx absent = all four)
 *   io.adc.read          {adc:[4], mv:[4], range_mv}
 *   io.i2c.scan          asynchronous i2cdetect on the module's bus,
 *                        event io.scan.done; io.i2c.scan.results = the cache
 *   io.bmp280.read       pressure + temperature (BMP280/BME280 at 0x77)
 *
 * The module is hot-pluggable: sysd binds/unbinds the driver with the slot,
 * so every path here is looked up again when the cached one disappears.
 *
 * Firmware fact this file depends on: writing GPIO_DIR clears the whole
 * OUT latch in the module firmware (SPEC §4.2). A direction change therefore
 * drops every output, so io.gpio.set rewrites the level of every output
 * line after the direction pass — one line at a time included. The same
 * applies to the driver's "high"/"low" direction shortcut, which is why it
 * is not used.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <regoggles_version.h>

#define IO_GPIO_LINES	8
#define IO_PWM_CH	4
#define IO_ADC_CH	4
#define IO_ADDR_LO	0x08
#define IO_ADDR_HI	0x77
#define IO_SCAN_MAX	(IO_ADDR_HI - IO_ADDR_LO + 1)
#define IO_SCAN_FILE	"/tmp/regoggles-io-scan.txt"
#define IO_SCAN_TIMEOUT_MS 15000
#define IO_PWM_PERIOD	255	/* sysfs period used as the duty denominator */
#define BMP280_ADDR	0x77
#define ADC_RANGE_MV	2000	/* internal reference divider: 0-2.0 V full scale */

static struct ubus_context *ctx;
static struct blob_buf b;
static struct blob_buf eb;	/* event payloads */

static int module_present(void);
static int module_bus_open(void);
static int gpio_state(int *dir, int *level);

/* ── small file helpers ─────────────────────────────────────────────── */

static int read_str(const char *path, char *out, size_t len)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(out, 1, len - 1, f);
	fclose(f);
	out[n] = '\0';
	out[strcspn(out, "\r\n")] = '\0';
	return 0;
}

static int write_str(const char *path, const char *val)
{
	FILE *f = fopen(path, "w");
	int rc;

	if (!f)
		return -1;
	rc = fputs(val, f);
	fclose(f);
	return rc < 0 ? -1 : 0;
}

static uint32_t mono_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000ULL + t.tv_nsec / 1000000ULL);
}

/* ── discovery (re-run when a cached path is gone: slot hot-plug) ───── */

static int gpio_base = -1;
static int pwm_chip = -1;
static int i2c_bus = -1;
static char iio_dir[160];
static char ident_dir[160];	/* the driver's i2c client sysfs dir */

static int find_gpio(void)
{
	DIR *d = opendir("/sys/class/gpio");
	struct dirent *e;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char p[192], label[64];

		if (strncmp(e->d_name, "gpiochip", 8))
			continue;
		snprintf(p, sizeof(p), "/sys/class/gpio/%s/label", e->d_name);
		if (read_str(p, label, sizeof(label)))
			continue;
		if (!strcmp(label, "samd21-bridge")) {
			gpio_base = atoi(e->d_name + 8);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static int gpio_ready(void)
{
	if (gpio_base >= 0) {
		char p[64];

		snprintf(p, sizeof(p), "/sys/class/gpio/gpiochip%d", gpio_base);
		if (access(p, F_OK) == 0)
			return 0;
		gpio_base = -1;		/* the module left, or the chip came back elsewhere */
	}
	return find_gpio();
}

static int find_pwm(void)
{
	DIR *d = opendir("/sys/class/pwm");
	struct dirent *e;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char p[192], line[256];
		FILE *f;
		int hit = 0;

		if (strncmp(e->d_name, "pwmchip", 7))
			continue;
		snprintf(p, sizeof(p), "/sys/class/pwm/%s/device/uevent", e->d_name);
		f = fopen(p, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f))
			if (strstr(line, "samd21-bridge"))
				hit = 1;
		fclose(f);
		if (!hit)
			continue;
		pwm_chip = atoi(e->d_name + 7);
		closedir(d);
		return 0;
	}
	closedir(d);
	return -1;
}

static int pwm_ready(void)
{
	if (pwm_chip >= 0) {
		char p[64];

		snprintf(p, sizeof(p), "/sys/class/pwm/pwmchip%d", pwm_chip);
		if (access(p, F_OK) == 0)
			return 0;
		pwm_chip = -1;
	}
	return find_pwm();
}

static int find_iio(void)
{
	DIR *d = opendir("/sys/bus/iio/devices");
	struct dirent *e;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char p[192], name[64];

		if (strncmp(e->d_name, "iio:device", 10))
			continue;
		snprintf(p, sizeof(p), "/sys/bus/iio/devices/%s/name", e->d_name);
		if (read_str(p, name, sizeof(name)))
			continue;
		if (!strcmp(name, "samd21-bridge")) {
			snprintf(iio_dir, sizeof(iio_dir),
				 "/sys/bus/iio/devices/%s", e->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static int iio_ready(void)
{
	if (iio_dir[0] && access(iio_dir, F_OK) == 0)
		return 0;
	return find_iio();
}

static int find_i2c(void)
{
	DIR *d = opendir("/sys/class/i2c-adapter");
	struct dirent *e;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char p[192], name[64];

		if (strncmp(e->d_name, "i2c-", 4))
			continue;
		snprintf(p, sizeof(p), "/sys/class/i2c-adapter/%s/name", e->d_name);
		if (read_str(p, name, sizeof(name)))
			continue;
		if (!strcmp(name, "samd21-bridge-fwd")) {
			i2c_bus = atoi(e->d_name + 4);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static int i2c_ready(void)
{
	char p[32];

	if (i2c_bus >= 0) {
		snprintf(p, sizeof(p), "/dev/i2c-%d", i2c_bus);
		if (access(p, F_OK) == 0)
			return 0;
	}
	i2c_bus = -1;
	return find_i2c();
}

static int find_ident(void)
{
	DIR *d = opendir("/sys/bus/i2c/devices");
	struct dirent *e;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char p[192], name[64];

		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%s/name", e->d_name);
		if (read_str(p, name, sizeof(name)))
			continue;
		if (!strcmp(name, "samd21-bridge")) {
			snprintf(ident_dir, sizeof(ident_dir),
				 "/sys/bus/i2c/devices/%s", e->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static void module_identity(char *ver, size_t vlen, char *build, size_t blen)
{
	char p[224];

	if (ver)
		ver[0] = '\0';
	if (build)
		build[0] = '\0';
	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return;
	if (ver) {
		snprintf(p, sizeof(p), "%s/version", ident_dir);
		read_str(p, ver, vlen);
	}
	if (build) {
		snprintf(p, sizeof(p), "%s/build_id", ident_dir);
		read_str(p, build, blen);
	}
}

/* The driver is bound to the client: the module is reachable through it and a
 * sysfs write has a chance to succeed. The client device itself stays in
 * /sys/bus/i2c/devices across a slot power cut (only the driver is detached),
 * so the driver symlink is the signal, not the device. */
static int module_present(void)
{
	char p[224];

	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return 0;
	snprintf(p, sizeof(p), "%s/driver", ident_dir);
	return access(p, F_OK) == 0;
}

/* ── GPIO (sysfs of the driver's gpiochip) ──────────────────────────── */

/* Only the write path uses sysfs. Before any export, the chip must still be
 * ours: gpiochip_remove() sets gdev->chip to NULL and this kernel's
 * export_store does not check it, so exporting a chip that is being removed
 * (module unplugged) NULL-derefs and kills the writer. Reading the label first
 * closes that window to the instants around the removal itself. */
static int gpio_path(int line, const char *attr, char *out, size_t len)
{
	char dir[80], chip[64], label[64], n[16];

	if (gpio_base < 0)
		return -1;
	snprintf(chip, sizeof(chip), "/sys/class/gpio/gpiochip%d", gpio_base);
	snprintf(dir, sizeof(dir), "%s/label", chip);
	if (read_str(dir, label, sizeof(label)) || strcmp(label, "samd21-bridge"))
		return -1;
	snprintf(dir, sizeof(dir), "/sys/class/gpio/gpio%d", gpio_base + line);
	if (access(dir, F_OK) != 0) {
		snprintf(n, sizeof(n), "%d", gpio_base + line);
		if (write_str("/sys/class/gpio/export", n) && access(dir, F_OK) != 0)
			return -1;
	}
	snprintf(out, len, "%s/%s", dir, attr);
	return 0;
}

/* direction pass first, then every output's level: a GPIO_DIR write clears
 * the module's whole OUT latch, so the level pass must come after all of
 * them */
static int gpio_apply(int dir, int level)
{
	int i;

	for (i = 0; i < IO_GPIO_LINES; i++) {
		char p[128];

		if (gpio_path(i, "direction", p, sizeof(p)))
			return -1;
		if (write_str(p, (dir & (1 << i)) ? "out" : "in"))
			return -1;
	}
	for (i = 0; i < IO_GPIO_LINES; i++) {
		char p[128];

		if (!(dir & (1 << i)))
			continue;
		if (gpio_path(i, "value", p, sizeof(p)))
			return -1;
		if (write_str(p, (level & (1 << i)) ? "1" : "0"))
			return -1;
	}
	return 0;
}

/* ── PWM (sysfs of the driver's pwmchip) ────────────────────────────── */

/* Is the pwmchip still the module's? Same removal race as the GPIO export. */
static int pwmchip_alive(void)
{
	char p[96], line[256];
	FILE *f;
	int hit = 0;

	snprintf(p, sizeof(p), "/sys/class/pwm/pwmchip%d/device/uevent", pwm_chip);
	f = fopen(p, "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, "samd21-bridge"))
			hit = 1;
	fclose(f);
	return hit;
}

/* Returns 1 when the channel is not exported and @create is 0: the read
 * path reports 0/0 instead of exporting, so a status poll never writes to a
 * chip that may be going away. */
static int pwm_path(int ch, const char *attr, char *out, size_t len, int create)
{
	char dir[80], n[8];

	snprintf(dir, sizeof(dir), "/sys/class/pwm/pwmchip%d/pwm%d", pwm_chip, ch);
	if (access(dir, F_OK) != 0) {
		if (!create)
			return 1;
		if (pwm_chip < 0 || !pwmchip_alive())
			return -1;
		snprintf(n, sizeof(n), "%d", ch);
		snprintf(dir, sizeof(dir), "/sys/class/pwm/pwmchip%d/export", pwm_chip);
		if (write_str(dir, n) && access(dir, F_OK) != 0)
			return -1;
		snprintf(dir, sizeof(dir), "/sys/class/pwm/pwmchip%d/pwm%d", pwm_chip, ch);
	}
	snprintf(out, len, "%s/%s", dir, attr);
	return 0;
}

static int pwm_read(int *duty, int *enabled)
{
	int i;

	for (i = 0; i < IO_PWM_CH; i++) {
		char p[128], s[32];
		long period, d;
		int en, rc;

		duty[i] = 0;
		enabled[i] = 0;
		rc = pwm_path(i, "period", p, sizeof(p), 0);
		if (rc) {
			/* not exported: report 0/0 without exporting */
			if (rc == 1)
				continue;
			return -1;
		}
		if (read_str(p, s, sizeof(s)))
			return -1;
		period = atol(s);
		if (pwm_path(i, "duty_cycle", p, sizeof(p), 0) || read_str(p, s, sizeof(s)))
			return -1;
		d = atol(s);
		if (pwm_path(i, "enable", p, sizeof(p), 0) || read_str(p, s, sizeof(s)))
			return -1;
		en = atoi(s);
		enabled[i] = en;
		duty[i] = (en && period > 0) ? (int)((d * 255 + period / 2) / period) : 0;
	}
	return 0;
}

static int pwm_write(int ch, int duty)
{
	char p[128], s[32];

	if (duty < 0 || duty > 255)
		return -1;
	if (pwm_path(ch, "period", p, sizeof(p), 1))
		return -1;
	read_str(p, s, sizeof(s));
	if (atol(s) != IO_PWM_PERIOD && write_str(p, "255"))
		return -1;
	if (pwm_path(ch, "duty_cycle", p, sizeof(p), 1))
		return -1;
	snprintf(s, sizeof(s), "%d", duty);
	if (write_str(p, s))
		return -1;
	if (pwm_path(ch, "enable", p, sizeof(p), 1))
		return -1;
	return write_str(p, duty ? "1" : "0");
}

/* ── ADC (IIO) ──────────────────────────────────────────────────────── */

static int adc_read(int *raw, int *mv)
{
	int i;

	for (i = 0; i < IO_ADC_CH; i++) {
		char p[192], s[32];
		int v;

		snprintf(p, sizeof(p), "%s/in_voltage%d_raw", iio_dir, i);
		if (read_str(p, s, sizeof(s)))
			return -1;
		v = atoi(s);
		if (v < 0 || v > 4095)
			return -1;
		raw[i] = v;
		mv[i] = (v * ADC_RANGE_MV + 2047) / 4095;
	}
	return 0;
}

/* ── extension I2C: register transfers on the forwarded bus ─────────── */

static int i2c_open(void)
{
	char p[32];

	if (i2c_ready())
		return -1;
	snprintf(p, sizeof(p), "/dev/i2c-%d", i2c_bus);
	return open(p, O_RDWR);
}

static int i2c_rdwr(int fd, int addr, const uint8_t *w, int wlen,
		    uint8_t *r, int rlen)
{
	struct i2c_msg msgs[2];
	struct i2c_rdwr_ioctl_data d;
	int n = 0;

	if (wlen) {
		msgs[n].addr = addr;
		msgs[n].flags = 0;
		msgs[n].len = wlen;
		msgs[n].buf = (uint8_t *)w;
		n++;
	}
	if (rlen) {
		msgs[n].addr = addr;
		msgs[n].flags = I2C_M_RD;
		msgs[n].len = rlen;
		msgs[n].buf = r;
		n++;
	}
	d.msgs = msgs;
	d.nmsgs = n;
	return ioctl(fd, I2C_RDWR, &d) < 0 ? -1 : 0;
}

static int i2c_read_reg(int fd, int addr, uint8_t reg, uint8_t *buf, int len)
{
	return i2c_rdwr(fd, addr, &reg, 1, buf, len);
}

static int i2c_write_reg(int fd, int addr, uint8_t reg, uint8_t val)
{
	uint8_t w[2] = { reg, val };

	return i2c_rdwr(fd, addr, w, 2, NULL, 0);
}

/* BMP280 calibration block 0x88 (datasheet §3.11.1); T1 and P1 unsigned */
struct bmp280_cal {
	uint16_t t1;
	int16_t t2, t3;
	uint16_t p1;
	int16_t p2, p3, p4, p5, p6, p7, p8, p9;
};

static int bmp280_cal_load(int fd, struct bmp280_cal *c)
{
	uint8_t b[24];

	if (i2c_read_reg(fd, BMP280_ADDR, 0x88, b, sizeof(b)))
		return -1;
	c->t1 = (uint16_t)(b[0] | (b[1] << 8));
	c->t2 = (int16_t)(b[2] | (b[3] << 8));
	c->t3 = (int16_t)(b[4] | (b[5] << 8));
	c->p1 = (uint16_t)(b[6] | (b[7] << 8));
	c->p2 = (int16_t)(b[8] | (b[9] << 8));
	c->p3 = (int16_t)(b[10] | (b[11] << 8));
	c->p4 = (int16_t)(b[12] | (b[13] << 8));
	c->p5 = (int16_t)(b[14] | (b[15] << 8));
	c->p6 = (int16_t)(b[16] | (b[17] << 8));
	c->p7 = (int16_t)(b[18] | (b[19] << 8));
	c->p8 = (int16_t)(b[20] | (b[21] << 8));
	c->p9 = (int16_t)(b[22] | (b[23] << 8));
	return 0;
}

/* datasheet 32-bit compensation: temperature in °C, pressure in Pa */
static void bmp280_compensate(const struct bmp280_cal *c, int32_t adc_p,
			      int32_t adc_t, double *temp_c, double *press_pa)
{
	double var1, var2, t_fine;
	double p;

	var1 = ((double)adc_t / 16384.0 - (double)c->t1 / 1024.0) * (double)c->t2;
	var2 = ((double)adc_t / 131072.0 - (double)c->t1 / 8192.0) *
	       ((double)adc_t / 131072.0 - (double)c->t1 / 8192.0) * (double)c->t3;
	t_fine = var1 + var2;
	*temp_c = t_fine / 5120.0;

	var1 = t_fine / 2.0 - 64000.0;
	var2 = var1 * var1 * (double)c->p6 / 32768.0;
	var2 = var2 + var1 * (double)c->p5 * 2.0;
	var2 = var2 / 4.0 + (double)c->p4 * 65536.0;
	var1 = ((double)c->p3 * var1 * var1 / 524288.0 + (double)c->p2 * var1) / 524288.0;
	var1 = (1.0 + var1 / 32768.0) * (double)c->p1;
	if (var1 == 0.0) {
		*press_pa = 0.0;
		return;
	}
	p = 1048576.0 - (double)adc_p;
	p = (p - var2 / 4096.0) * 6250.0 / var1;
	var1 = (double)c->p9 * p * p / 2147483648.0;
	var2 = p * (double)c->p8 / 32768.0;
	*press_pa = p + (var1 + var2 + (double)c->p7) / 16.0;
}

/* ── extension I2C scan (async: i2cdetect -y <bus>) ─────────────────── */

static struct {
	uint32_t addr[IO_SCAN_MAX];
	uint32_t count;
	int bus;
	uint32_t at;			/* wall clock, epoch s */
	uint32_t duration_ms;
	int ok;				/* a scan completed at least once */
} scan_cache;

static int scanning;
static uint32_t scan_started;
static struct uloop_process scan_proc;

static int scan_parse(void)
{
	FILE *f = fopen(IO_SCAN_FILE, "r");
	char line[256];
	int n = 0;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *tok, field[4];
		int row;

		tok = strtok(line, " \t");
		if (!tok || strlen(tok) < 3 || tok[2] != ':')
			continue;		/* the header or a warning line */
		field[0] = tok[0];
		field[1] = tok[1];
		field[2] = '\0';
		row = (int)strtol(field, NULL, 16);
		if (row < 0x00 || row > 0x70)
			continue;
		while ((tok = strtok(NULL, " \t\r\n"))) {
			char *end;
			long a;

			if (tok[0] == '-' || strlen(tok) != 2 || !strcmp(tok, "UU"))
				continue;
			a = strtol(tok, &end, 16);
			if (*end || a < 0 || a > 0x7f)
				continue;
			if (n < IO_SCAN_MAX)
				scan_cache.addr[n++] = (uint32_t)a;
		}
	}
	fclose(f);
	scan_cache.count = n;
	scan_cache.bus = i2c_bus;
	scan_cache.at = (uint32_t)time(NULL);
	scan_cache.duration_ms = mono_ms() - scan_started;
	scan_cache.ok = 1;
	return 0;
}

static void scan_fill(struct blob_buf *bb)
{
	uint32_t i;
	void *arr;

	blobmsg_add_u8(bb, "ok", scan_cache.ok);
	blobmsg_add_u8(bb, "scanning", scanning);
	blobmsg_add_u32(bb, "bus", scanning || scan_cache.bus <= 0 ?
			 (uint32_t)(i2c_bus > 0 ? i2c_bus : 0) :
			 (uint32_t)scan_cache.bus);
	blobmsg_add_u32(bb, "count", scan_cache.count);
	blobmsg_add_u32(bb, "duration_ms", scan_cache.duration_ms);
	if (scan_cache.at)
		blobmsg_add_u32(bb, "at", scan_cache.at);
	arr = blobmsg_open_array(bb, "addresses");
	for (i = 0; i < scan_cache.count; i++)
		blobmsg_add_u32(bb, NULL, scan_cache.addr[i]);
	blobmsg_close_array(bb, arr);
}

static void scan_done_cb(struct uloop_process *p, int ret)
{
	(void)p;
	scanning = 0;
	if (ret == 0)
		scan_parse();
	else
		printf("iod: i2cdetect exited %d\n", ret);
	blob_buf_init(&eb, 0);
	scan_fill(&eb);
	ubus_send_event(ctx, "io.scan.done", eb.head);
}

static void scan_timeout_cb(struct uloop_timeout *t)
{
	(void)t;
	if (scanning)
		kill(scan_proc.pid, SIGKILL);	/* scan_done_cb reaps it */
}
static struct uloop_timeout scan_watchdog = { .cb = scan_timeout_cb };

static int scan_start(void)
{
	pid_t pid;

	if (i2c_ready())
		return UBUS_STATUS_NO_DATA;
	if (scanning)
		return 0;
	pid = fork();
	if (pid < 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	if (pid == 0) {
		char bus[8];
		int fd = open(IO_SCAN_FILE, O_CREAT | O_TRUNC | O_WRONLY, 0644);

		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2)
				close(fd);
		}
		snprintf(bus, sizeof(bus), "%d", i2c_bus);
		execl("/usr/sbin/i2cdetect", "i2cdetect", "-y", bus, (char *)NULL);
		execlp("i2cdetect", "i2cdetect", "-y", bus, (char *)NULL);
		_exit(127);
	}
	scan_proc.pid = pid;
	scan_proc.cb = scan_done_cb;
	uloop_process_add(&scan_proc);
	scanning = 1;
	scan_started = mono_ms();
	uloop_timeout_set(&scan_watchdog, IO_SCAN_TIMEOUT_MS);
	return 0;
}

/* ── ubus methods ───────────────────────────────────────────────────── */

static int iod_status(struct ubus_context *c, struct ubus_object *obj,
		      struct ubus_request_data *req, const char *method,
		      struct blob_attr *msg)
{
	char ver[32], build[32];
	int dir = 0, level = 0, duty[IO_PWM_CH], en[IO_PWM_CH];
	int present = module_present();
	void *t;

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "present", present);
	if (present) {
		module_identity(ver, sizeof(ver), build, sizeof(build));
		blobmsg_add_string(&b, "version", ver);
		blobmsg_add_string(&b, "build_id", build);
		if (!gpio_state(&dir, &level)) {
			t = blobmsg_open_table(&b, "gpio");
			blobmsg_add_u32(&b, "dir", dir);
			blobmsg_add_u32(&b, "in", level);
			blobmsg_close_table(&b, t);
		}
		if (!pwm_ready() && !pwm_read(duty, en)) {
			void *d, *e;
			int i;

			t = blobmsg_open_table(&b, "pwm");
			d = blobmsg_open_array(&b, "duty");
			for (i = 0; i < IO_PWM_CH; i++)
				blobmsg_add_u32(&b, NULL, duty[i]);
			blobmsg_close_array(&b, d);
			e = blobmsg_open_array(&b, "enabled");
			for (i = 0; i < IO_PWM_CH; i++)
				blobmsg_add_u32(&b, NULL, en[i]);
			blobmsg_close_array(&b, e);
			blobmsg_close_table(&b, t);
		}
	}
	t = blobmsg_open_table(&b, "i2c");
	blobmsg_add_u8(&b, "ready", i2c_ready() == 0);
	if (i2c_bus > 0)
		blobmsg_add_u32(&b, "bus", i2c_bus);
	blobmsg_close_table(&b, t);
	if (scan_cache.ok || scanning) {
		t = blobmsg_open_table(&b, "scan");
		scan_fill(&b);
		blobmsg_close_table(&b, t);
	}
	return ubus_send_reply(c, req, b.head);
}

static int iod_gpio_get(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	int dir, level;

	(void)obj; (void)method; (void)msg;
	if (!module_present() || gpio_state(&dir, &level))
		return UBUS_STATUS_NO_DATA;
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "dir", dir);
	blobmsg_add_u32(&b, "in", level);
	return ubus_send_reply(c, req, b.head);
}

enum { GP_LINE, GP_VALUE, GP_DIR, GP_OUT, __GP_MAX };
static const struct blobmsg_policy gpio_set_policy[__GP_MAX] = {
	[GP_LINE]  = { .name = "line",  .type = BLOBMSG_TYPE_INT32 },
	[GP_VALUE] = { .name = "value", .type = BLOBMSG_TYPE_INT32 },
	[GP_DIR]   = { .name = "dir",   .type = BLOBMSG_TYPE_INT32 },
	[GP_OUT]   = { .name = "out",   .type = BLOBMSG_TYPE_INT32 },
};

/* io.gpio.set {line?, value?, dir?, out?}
 *   {line, value}        one line as output at that level
 *   {value}              all eight as outputs at that level
 *   {dir, out?}          the whole direction mask (1=out) and levels
 * Outputs keep their level unless the call names them. */
static int iod_gpio_set(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__GP_MAX];
	int cur_dir, cur_level, dir, level;

	(void)obj; (void)method;
	blobmsg_parse(gpio_set_policy, __GP_MAX, tb, blob_data(msg), blob_len(msg));
	if (!module_present() || gpio_ready() || gpio_state(&cur_dir, &cur_level))
		return UBUS_STATUS_NO_DATA;
	dir = cur_dir;
	level = cur_level;
	if (tb[GP_DIR]) {
		int v = (int)blobmsg_get_u32(tb[GP_DIR]);

		if (v < 0 || v > 0xff)
			return UBUS_STATUS_INVALID_ARGUMENT;
		dir = v;
		/* a line that only now becomes an output starts low */
		level &= ~(dir & ~cur_dir);
	}
	if (tb[GP_OUT]) {
		int v = (int)blobmsg_get_u32(tb[GP_OUT]);

		if (v < 0 || v > 0xff)
			return UBUS_STATUS_INVALID_ARGUMENT;
		level = (level & ~dir) | (v & dir);
	}
	if (tb[GP_LINE]) {
		int line = (int)blobmsg_get_u32(tb[GP_LINE]);
		int value;

		if (line < 0 || line >= IO_GPIO_LINES || !tb[GP_VALUE])
			return UBUS_STATUS_INVALID_ARGUMENT;
		value = (int)blobmsg_get_u32(tb[GP_VALUE]);
		if (value != 0 && value != 1)
			return UBUS_STATUS_INVALID_ARGUMENT;
		dir |= 1 << line;
		level = (level & ~(1 << line)) | (value << line);
	} else if (tb[GP_VALUE]) {
		int value = (int)blobmsg_get_u32(tb[GP_VALUE]);

		if (value != 0 && value != 1)
			return UBUS_STATUS_INVALID_ARGUMENT;
		dir = 0xff;
		level = value ? 0xff : 0x00;
	}
	if (gpio_apply(dir, level))
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "dir", dir);
	blobmsg_add_u32(&b, "in", level);
	return ubus_send_reply(c, req, b.head);
}

static int iod_pwm_get(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	int duty[IO_PWM_CH], en[IO_PWM_CH], i;
	void *a, *e;

	(void)obj; (void)method; (void)msg;
	if (pwm_ready() || pwm_read(duty, en))
		return UBUS_STATUS_NO_DATA;
	blob_buf_init(&b, 0);
	a = blobmsg_open_array(&b, "duty");
	for (i = 0; i < IO_PWM_CH; i++)
		blobmsg_add_u32(&b, NULL, duty[i]);
	blobmsg_close_array(&b, a);
	e = blobmsg_open_array(&b, "enabled");
	for (i = 0; i < IO_PWM_CH; i++)
		blobmsg_add_u32(&b, NULL, en[i]);
	blobmsg_close_array(&b, e);
	return ubus_send_reply(c, req, b.head);
}

enum { PW_IDX, PW_DUTY, __PW_MAX };
static const struct blobmsg_policy pwm_set_policy[__PW_MAX] = {
	[PW_IDX]  = { .name = "idx",  .type = BLOBMSG_TYPE_INT32 },
	[PW_DUTY] = { .name = "duty", .type = BLOBMSG_TYPE_INT32 },
};

static int iod_pwm_set(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__PW_MAX];
	int duty, from = 0, to = IO_PWM_CH - 1, i;
	int cur[IO_PWM_CH], en[IO_PWM_CH];
	void *a;

	(void)obj; (void)method;
	blobmsg_parse(pwm_set_policy, __PW_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[PW_DUTY])
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (pwm_ready() || pwm_read(cur, en))
		return UBUS_STATUS_NO_DATA;
	duty = (int)blobmsg_get_u32(tb[PW_DUTY]);
	if (duty < 0 || duty > 255)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[PW_IDX]) {
		int idx = (int)blobmsg_get_u32(tb[PW_IDX]);

		if (idx < 0 || idx >= IO_PWM_CH)
			return UBUS_STATUS_INVALID_ARGUMENT;
		from = to = idx;
	}
	for (i = from; i <= to; i++) {
		if (pwm_write(i, duty))
			return UBUS_STATUS_UNKNOWN_ERROR;
		cur[i] = duty;
	}
	blob_buf_init(&b, 0);
	a = blobmsg_open_array(&b, "duty");
	for (i = 0; i < IO_PWM_CH; i++)
		blobmsg_add_u32(&b, NULL, cur[i]);
	blobmsg_close_array(&b, a);
	return ubus_send_reply(c, req, b.head);
}

static int iod_adc_read(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	int raw[IO_ADC_CH], mv[IO_ADC_CH], i;
	void *a, *v;

	(void)obj; (void)method; (void)msg;
	if (iio_ready() || adc_read(raw, mv))
		return UBUS_STATUS_NO_DATA;
	blob_buf_init(&b, 0);
	a = blobmsg_open_array(&b, "adc");
	for (i = 0; i < IO_ADC_CH; i++)
		blobmsg_add_u32(&b, NULL, raw[i]);
	blobmsg_close_array(&b, a);
	v = blobmsg_open_array(&b, "mv");
	for (i = 0; i < IO_ADC_CH; i++)
		blobmsg_add_u32(&b, NULL, mv[i]);
	blobmsg_close_array(&b, v);
	blobmsg_add_u32(&b, "range_mv", ADC_RANGE_MV);
	return ubus_send_reply(c, req, b.head);
}

static int iod_i2c_scan(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	int rc;

	(void)obj; (void)method; (void)msg;
	rc = scan_start();
	if (rc)
		return rc;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	blobmsg_add_u8(&b, "scanning", 1);
	blobmsg_add_u32(&b, "bus", i2c_bus);
	return ubus_send_reply(c, req, b.head);
}

static int iod_i2c_results(struct ubus_context *c, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	if (i2c_ready() && !scan_cache.ok)
		return UBUS_STATUS_NO_DATA;
	blob_buf_init(&b, 0);
	scan_fill(&b);
	return ubus_send_reply(c, req, b.head);
}

/* One complete BMP280 sample. The forwarded bus does not tolerate a
 * back-to-back transfer stream (the module engine is paced by the kernel
 * driver per transfer, but a burst of four still trips it): a few ms
 * between the transfers is enough, and the caller retries a whole attempt.
 * Returns 0 on success, -1 on a bus error, -2 on an answering non-BMP chip. */
#define BMP280_GAP_US	4000
#define BMP280_ATTEMPTS	3

static int bmp280_sample(int fd, struct bmp280_cal *cal, int *chip,
			 double *temp_c, double *press_pa)
{
	uint8_t id, d[6];
	int32_t adc_p, adc_t;

	if (i2c_read_reg(fd, BMP280_ADDR, 0xD0, &id, 1))
		return -1;
	*chip = id;
	if (id != 0x58 && id != 0x60)
		return -2;
	usleep(BMP280_GAP_US);
	if (bmp280_cal_load(fd, cal))
		return -1;
	usleep(BMP280_GAP_US);
	/* normal mode, temperature x1, pressure x1 — written on every read so
	 * the chip measures again after a module power cycle */
	if (i2c_write_reg(fd, BMP280_ADDR, 0xF4, 0x27))
		return -1;
	usleep(BMP280_GAP_US);
	if (i2c_read_reg(fd, BMP280_ADDR, 0xF7, d, sizeof(d)))
		return -1;
	adc_p = ((int32_t)d[0] << 12) | ((int32_t)d[1] << 4) | (d[2] >> 4);
	adc_t = ((int32_t)d[3] << 12) | ((int32_t)d[4] << 4) | (d[5] >> 4);
	bmp280_compensate(cal, adc_p, adc_t, temp_c, press_pa);
	return 0;
}

static int iod_bmp280_read(struct ubus_context *c, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct bmp280_cal cal;
	double temp_c = 0, press_pa = 0;
	char id[8];
	int fd, chip = -1, rc = -1, attempt;

	(void)obj; (void)method; (void)msg;
	fd = i2c_open();
	if (fd < 0)
		return UBUS_STATUS_NO_DATA;
	for (attempt = 0; attempt < BMP280_ATTEMPTS; attempt++) {
		rc = bmp280_sample(fd, &cal, &chip, &temp_c, &press_pa);
		if (rc != -1)
			break;
		usleep(15000);
	}
	close(fd);
	if (rc == -1)
		return UBUS_STATUS_NO_DATA;
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "bus", i2c_bus);
	blobmsg_add_u32(&b, "address", BMP280_ADDR);
	snprintf(id, sizeof(id), "0x%02x", chip);
	blobmsg_add_string(&b, "chip_id", id);
	if (rc == -2) {
		blobmsg_add_u8(&b, "present", 0);
		return ubus_send_reply(c, req, b.head);
	}
	blobmsg_add_u8(&b, "present", 1);
	blobmsg_add_double(&b, "temperature_c", temp_c);
	blobmsg_add_double(&b, "pressure_hpa", press_pa / 100.0);
	blobmsg_add_u32(&b, "at", (uint32_t)time(NULL));
	return ubus_send_reply(c, req, b.head);
}

/* ── module self-check (the MODULE2 protocol smoke, straight on TWI1) ──
 *
 * io.status goes through the driver and only proves that it bound at probe
 * time. The self-check asks the module itself: the register set of the
 * protocol test manual (ID, VERSION, BUILD_ID, FW_STATE, BOOT_VER,
 * CONFIG_STATE) read over TWI1 at 0x21. The driver holds that address, so the
 * i2c-dev handle is bound with I2C_SLAVE_FORCE (what `i2ctransfer -f` does).
 * These are pure reads of registers the driver does not shadow (its shadows
 * are GPIO_DIR / GPIO_OUT), and the daemon's uloop runs one method at a time,
 * so they never overlap with its own driver-backed transfers.
 *
 * A module that is not powered simply does not answer: the reply is ok:false
 * with error "no-answer" (200, not an error — it is a status).
 */
#define SELFCHECK_ATTEMPTS	3
#define SELFCHECK_GAP_US	2000
#define RG_REG_ID		0x00
#define RG_REG_VERSION		0x01
#define RG_REG_BUILD		0x02
#define RG_REG_FW_STATE		0x06
#define RG_REG_BOOT_VER		0x07
#define RG_REG_CFG_STATE	0x0b
#define RG_MODULE_ID		0x21
#define RG_PROTO_VERSION_MIN	0x21

static int selfcheck_bus = 1;
static int selfcheck_addr = RG_MODULE_ID;
static int selfcheck_tries;

static void selfcheck_target(void)
{
	const char *base;

	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return;
	base = strrchr(ident_dir, '/');
	if (!base)
		return;
	base++;
	if (sscanf(base, "%d-%x", &selfcheck_bus, &selfcheck_addr) != 2) {
		selfcheck_bus = 1;
		selfcheck_addr = RG_MODULE_ID;
	}
}

static int selfcheck_read(int fd, uint8_t reg, uint8_t *buf, int len)
{
	int i;

	for (i = 0; i < SELFCHECK_ATTEMPTS; i++) {
		selfcheck_tries++;
		if (!i2c_read_reg(fd, selfcheck_addr, reg, buf, len))
			return 0;
		usleep(SELFCHECK_GAP_US);
	}
	return -1;
}

#define RG_REG_GPIO_DIR	0x10
#define RG_REG_GPIO_IN	0x12

/* A handle bound to the module itself (TWI1, 0x21), for the read-only
 * registers the driver does not shadow. */
static int module_bus_open(void)
{
	char p[32];
	int fd;

	selfcheck_target();
	snprintf(p, sizeof(p), "/dev/i2c-%d", selfcheck_bus);
	fd = open(p, O_RDWR);
	if (fd < 0)
		return -1;
	if (ioctl(fd, I2C_SLAVE_FORCE, selfcheck_addr) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* GPIO_DIR / GPIO_IN straight from the module. The sysfs route needs an
 * export write, and writing export while the driver is being unbound (module
 * unplugged) NULL-derefs this kernel (gpiochip_remove sets gdev->chip NULL,
 * export_store does not check it) and kills iod. These registers are not
 * shadowed by the driver, so reading them is side-effect free. */
static int gpio_state(int *dir, int *level)
{
	uint8_t d = 0, l = 0;
	int fd = module_bus_open();

	if (fd < 0)
		return -1;
	if (selfcheck_read(fd, RG_REG_GPIO_DIR, &d, 1)) {
		close(fd);
		return -1;
	}
	usleep(SELFCHECK_GAP_US);
	if (selfcheck_read(fd, RG_REG_GPIO_IN, &l, 1)) {
		close(fd);
		return -1;
	}
	close(fd);
	*dir = d;
	*level = l;
	return 0;
}

static int iod_selfcheck(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	uint8_t id = 0, ver = 0, build[4] = { 0 }, fw = 0, boot = 0, cfg = 0;
	uint32_t u32build, t0 = mono_ms();
	const char *error = NULL;
	char p[32], s[24];
	int fd = -1, ok = 0, id_ok = 0;

	(void)obj; (void)method; (void)msg;
	selfcheck_target();
	selfcheck_tries = 0;
	snprintf(p, sizeof(p), "/dev/i2c-%d", selfcheck_bus);
	fd = open(p, O_RDWR);
	if (fd < 0) {
		error = "bus-unavailable";
		goto reply;
	}
	if (ioctl(fd, I2C_SLAVE_FORCE, selfcheck_addr) < 0) {
		error = "bus-unavailable";
		goto reply;
	}
	if (selfcheck_read(fd, RG_REG_ID, &id, 1)) {
		error = "no-answer";
		goto reply;
	}
	id_ok = 1;
	if (id != RG_MODULE_ID) {
		error = "bad-id";
		goto reply;
	}
	usleep(SELFCHECK_GAP_US);
	if (selfcheck_read(fd, RG_REG_VERSION, &ver, 1)) {
		error = "no-answer";
		goto reply;
	}
	usleep(SELFCHECK_GAP_US);
	if (selfcheck_read(fd, RG_REG_BUILD, build, 4)) {
		error = "no-answer";
		goto reply;
	}
	usleep(SELFCHECK_GAP_US);
	if (selfcheck_read(fd, RG_REG_FW_STATE, &fw, 1)) {
		error = "no-answer";
		goto reply;
	}
	usleep(SELFCHECK_GAP_US);
	if (selfcheck_read(fd, RG_REG_BOOT_VER, &boot, 1)) {
		error = "no-answer";
		goto reply;
	}
	usleep(SELFCHECK_GAP_US);
	if (selfcheck_read(fd, RG_REG_CFG_STATE, &cfg, 1)) {
		error = "no-answer";
		goto reply;
	}
	ok = ver >= RG_PROTO_VERSION_MIN;
	if (!ok)
		error = "bad-version";

reply:
	if (fd >= 0)
		close(fd);
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", ok);
	blobmsg_add_u32(&b, "bus", selfcheck_bus);
	blobmsg_add_u32(&b, "address", selfcheck_addr);
	blobmsg_add_u32(&b, "duration_ms", mono_ms() - t0);
	blobmsg_add_u32(&b, "tries", selfcheck_tries);
	if (error)
		blobmsg_add_string(&b, "error", error);
	if (id_ok) {
		blobmsg_add_u32(&b, "id", id);
		blobmsg_add_u32(&b, "version", ver);
		u32build = (uint32_t)build[0] | (uint32_t)build[1] << 8 |
			   (uint32_t)build[2] << 16 | (uint32_t)build[3] << 24;
		snprintf(s, sizeof(s), "0x%08x", u32build);
		blobmsg_add_string(&b, "build_id", s);
		blobmsg_add_u32(&b, "fw_state", fw);
		blobmsg_add_u8(&b, "slot_a", (fw & 0x01) != 0);
		blobmsg_add_u8(&b, "slot_b", (fw & 0x02) != 0);
		blobmsg_add_u8(&b, "active_b", (fw & 0x04) != 0);
		blobmsg_add_u8(&b, "bootloader", (fw & 0x08) != 0);
		blobmsg_add_u32(&b, "boot_version", boot);
		blobmsg_add_u32(&b, "config_state", cfg);
	}
	return ubus_send_reply(c, req, b.head);
}

static int attr_get_u32(const char *name, unsigned int *out)
{
	char p[224], s[64], *end;
	unsigned long v;

	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return -1;
	snprintf(p, sizeof(p), "%s/%s", ident_dir, name);
	if (read_str(p, s, sizeof(s)))
		return -1;
	errno = 0;
	v = strtoul(s, &end, 0);
	if (end == s || errno)
		return -1;
	*out = (unsigned int)v;
	return 0;
}

static int attr_set_u32(const char *name, unsigned int val)
{
	char p[224], s[32];

	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return -1;
	snprintf(p, sizeof(p), "%s/%s", ident_dir, name);
	snprintf(s, sizeof(s), "%u", val);
	return write_str(p, s);
}

/* ── interrupt aggregation (8 sources -> PA15 -> V881 PH6) ─────────────
 * The driver owns the module registers and the PH6 receive counters; this
 * service only reads and writes its sysfs attributes. Firmware older than
 * v2.3 has no aggregator block — report supported=false instead of an
 * error so the page can explain it. */
static int irq_supported(void)
{
	char ver[32], p[224];
	unsigned maj = 0, min = 0;

	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return 0;
	/* Both halves must exist: a v2.3 module behind an older driver
	 * reports the new version but has no aggregator attributes. */
	snprintf(p, sizeof(p), "%s/intfwd_rise", ident_dir);
	if (access(p, F_OK))
		return 0;
	module_identity(ver, sizeof(ver), NULL, 0);
	if (sscanf(ver, "%u.%u", &maj, &min) != 2)
		return 0;
	return maj > 2 || (maj == 2 && min >= 3);
}

static void irq_line_counts(unsigned int *lc)
{
	char p[224], s[160], *q;
	unsigned int i;

	for (i = 0; i < 8; i++)
		lc[i] = 0;
	if ((!ident_dir[0] || access(ident_dir, F_OK)) && find_ident())
		return;
	snprintf(p, sizeof(p), "%s/intfwd_line_count", ident_dir);
	if (read_str(p, s, sizeof(s)))
		return;
	q = s;
	for (i = 0; i < 8; i++) {
		char *end;
		unsigned long v = strtoul(q, &end, 10);

		if (end == q)
			break;
		lc[i] = (unsigned int)v;
		q = end;
	}
}

static void irq_fill(void)
{
	unsigned int en = 0, rise = 0, fall = 0, pend = 0, level = 0;
	unsigned int total = 0, rx = 0, rxlast = 0, err = 0;
	unsigned int lc[8];
	struct blob_attr *arr;
	int rx_ok;
	unsigned int i;

	attr_get_u32("intfwd_enable", &en);
	attr_get_u32("intfwd_rise", &rise);
	attr_get_u32("intfwd_fall", &fall);
	attr_get_u32("intfwd_pending", &pend);
	attr_get_u32("intfwd_level", &level);
	attr_get_u32("intfwd_count", &total);
	attr_get_u32("irq_errors", &err);
	irq_line_counts(lc);
	rx_ok = attr_get_u32("rx_count", &rx) == 0;
	if (rx_ok)
		attr_get_u32("rx_last_ms", &rxlast);

	blobmsg_add_u8(&b, "supported", 1);
	blobmsg_add_u8(&b, "enabled", !!en);
	blobmsg_add_u32(&b, "rise", rise);
	blobmsg_add_u32(&b, "fall", fall);
	blobmsg_add_u32(&b, "pending", pend);
	blobmsg_add_u32(&b, "level", level);
	blobmsg_add_u32(&b, "total", total);
	arr = blobmsg_open_array(&b, "line_count");
	for (i = 0; i < 8; i++)
		blobmsg_add_u32(&b, NULL, lc[i]);
	blobmsg_close_array(&b, arr);
	blobmsg_add_u8(&b, "rx_supported", rx_ok);
	blobmsg_add_u32(&b, "rx_count", rx);
	blobmsg_add_u32(&b, "rx_last_ms", rxlast);
	blobmsg_add_u32(&b, "errors", err);
}

static int iod_irq_get(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	if (!module_present())
		return UBUS_STATUS_NO_DATA;
	blob_buf_init(&b, 0);
	if (!irq_supported()) {
		blobmsg_add_u8(&b, "supported", 0);
		return ubus_send_reply(c, req, b.head);
	}
	irq_fill();
	return ubus_send_reply(c, req, b.head);
}

enum { IRQ_ENABLED, IRQ_RISE, IRQ_FALL, __IRQ_MAX };
static const struct blobmsg_policy irq_set_policy[__IRQ_MAX] = {
	[IRQ_ENABLED] = { .name = "enabled", .type = BLOBMSG_TYPE_INT32 },
	[IRQ_RISE]    = { .name = "rise",    .type = BLOBMSG_TYPE_INT32 },
	[IRQ_FALL]    = { .name = "fall",    .type = BLOBMSG_TYPE_INT32 },
};

/* io.irq.set {enabled?, rise?, fall?}
 *   rise/fall: 8-bit masks, bit n = GPIO n. Zero disables all edges.
 * Disable first when turning off, enable last when turning on, so a mask
 * change never leaves a half-configured line driving PH6. */
static int iod_irq_set(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__IRQ_MAX];
	int en = -1;

	(void)obj; (void)method;
	blobmsg_parse(irq_set_policy, __IRQ_MAX, tb, blob_data(msg), blob_len(msg));
	if (!module_present())
		return UBUS_STATUS_NO_DATA;
	if (!irq_supported())
		return UBUS_STATUS_NOT_SUPPORTED;

	if (tb[IRQ_ENABLED]) {
		en = (int)blobmsg_get_u32(tb[IRQ_ENABLED]);
		if (en != 0 && en != 1)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (tb[IRQ_RISE] && blobmsg_get_u32(tb[IRQ_RISE]) > 0xff)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[IRQ_FALL] && blobmsg_get_u32(tb[IRQ_FALL]) > 0xff)
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (en == 0 && attr_set_u32("intfwd_enable", 0))
		return UBUS_STATUS_UNKNOWN_ERROR;
	if (tb[IRQ_RISE] && attr_set_u32("intfwd_rise",
					blobmsg_get_u32(tb[IRQ_RISE])))
		return UBUS_STATUS_UNKNOWN_ERROR;
	if (tb[IRQ_FALL] && attr_set_u32("intfwd_fall",
					blobmsg_get_u32(tb[IRQ_FALL])))
		return UBUS_STATUS_UNKNOWN_ERROR;
	if (en == 1 && attr_set_u32("intfwd_enable", 1))
		return UBUS_STATUS_UNKNOWN_ERROR;

	blob_buf_init(&b, 0);
	irq_fill();
	return ubus_send_reply(c, req, b.head);
}

static const struct blobmsg_policy irq_mask_policy[] = {
	{ .name = "mask", .type = BLOBMSG_TYPE_INT32 },
};

/* io.irq.clear {mask?} — write 1s to the pending source bits; absent mask
 * clears all eight. Does not touch the counters (see io.irq.reset). */
static int iod_irq_clear(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[1];
	unsigned int mask = 0xff;

	(void)obj; (void)method;
	if (msg)
		blobmsg_parse(irq_mask_policy, 1, tb, blob_data(msg), blob_len(msg));
	else
		memset(tb, 0, sizeof(tb));
	if (!module_present())
		return UBUS_STATUS_NO_DATA;
	if (!irq_supported())
		return UBUS_STATUS_NOT_SUPPORTED;
	if (tb[0]) {
		mask = blobmsg_get_u32(tb[0]);
		if (mask > 0xff)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (attr_set_u32("intfwd_clear", mask))
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&b, 0);
	irq_fill();
	return ubus_send_reply(c, req, b.head);
}

/* io.irq.fire {mask} — set source bits without an edge, for path tests. */
static int iod_irq_fire(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[1];
	unsigned int mask;

	(void)obj; (void)method;
	if (!module_present())
		return UBUS_STATUS_NO_DATA;
	if (!irq_supported())
		return UBUS_STATUS_NOT_SUPPORTED;
	if (!msg)
		return UBUS_STATUS_INVALID_ARGUMENT;
	blobmsg_parse(irq_mask_policy, 1, tb, blob_data(msg), blob_len(msg));
	if (!tb[0])
		return UBUS_STATUS_INVALID_ARGUMENT;
	mask = blobmsg_get_u32(tb[0]);
	if (!mask || mask > 0xff)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (attr_set_u32("intfwd_fire", mask))
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&b, 0);
	irq_fill();
	return ubus_send_reply(c, req, b.head);
}

/* io.irq.reset — clear every pending source and every counter. */
static int iod_irq_reset(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	if (!module_present())
		return UBUS_STATUS_NO_DATA;
	if (!irq_supported())
		return UBUS_STATUS_NOT_SUPPORTED;
	if (attr_set_u32("intfwd_reset", 1))
		return UBUS_STATUS_UNKNOWN_ERROR;
	attr_set_u32("rx_clear", 1);	/* absent without the PH6 IRQ */
	blob_buf_init(&b, 0);
	irq_fill();
	return ubus_send_reply(c, req, b.head);
}

static const struct ubus_method iod_methods[] = {
	UBUS_METHOD_NOARG("io.status", iod_status),
	UBUS_METHOD_NOARG("io.selfcheck", iod_selfcheck),
	UBUS_METHOD_NOARG("io.gpio.get", iod_gpio_get),
	UBUS_METHOD("io.gpio.set", iod_gpio_set, gpio_set_policy),
	UBUS_METHOD_NOARG("io.pwm.get", iod_pwm_get),
	UBUS_METHOD("io.pwm.set", iod_pwm_set, pwm_set_policy),
	UBUS_METHOD_NOARG("io.adc.read", iod_adc_read),
	UBUS_METHOD_NOARG("io.i2c.scan", iod_i2c_scan),
	UBUS_METHOD_NOARG("io.i2c.scan.results", iod_i2c_results),
	UBUS_METHOD_NOARG("io.bmp280.read", iod_bmp280_read),
	UBUS_METHOD_NOARG("io.irq.get", iod_irq_get),
	UBUS_METHOD("io.irq.set", iod_irq_set, irq_set_policy),
	UBUS_METHOD("io.irq.clear", iod_irq_clear, irq_mask_policy),
	UBUS_METHOD("io.irq.fire", iod_irq_fire, irq_mask_policy),
	UBUS_METHOD_NOARG("io.irq.reset", iod_irq_reset),
};

static struct ubus_object_type iod_type =
	UBUS_OBJECT_TYPE("regoggles.io", iod_methods);

static struct ubus_object iod_obj = {
	.name = "regoggles.io",
	.type = &iod_type,
	.methods = iod_methods,
	.n_methods = ARRAY_SIZE(iod_methods),
};

static void sighandler(int sig)
{
	(void)sig;
	uloop_end();
}

int main(void)
{
	signal(SIGTERM, sighandler);
	signal(SIGINT, sighandler);
	signal(SIGPIPE, SIG_IGN);
	uloop_init();
	ctx = ubus_connect(NULL);
	if (!ctx) {
		fprintf(stderr, "iod: ubus_connect failed\n");
		return 1;
	}
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &iod_obj)) {
		fprintf(stderr, "iod: ubus_add_object failed\n");
		ubus_free(ctx);
		return 1;
	}
	regoggles_version_publish("regoggles-iod");
	uloop_run();
	uloop_done();
	ubus_free(ctx);
	return 0;
}