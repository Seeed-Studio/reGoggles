/* versions.c — regoggles.system: sys.versions.
 *
 * Which build is this, and is every part of it that build? Four sources,
 * compared into one verdict:
 *  - the image: /etc/regoggles_version — the release version, the build
 *    date, the git commit and the dirty flag setup.sh stamped at build
 *  - the packages: /usr/lib/opkg/status — what the build installed, and
 *    what an opkg-installed ipk changed since (name, version-release)
 *  - the services: /var/regoggles/version/<package> — each daemon's
 *    compiled-in version/build/commit/pid (regoggles_version.h), i.e. what
 *    is RUNNING (the pid must be the live daemon's), which differs from the
 *    package after an install that was not restarted, or after a hot deploy
 *    that never went through opkg
 *  - the kernel modules: the loaded srcversion (/sys/module/<n>) and the
 *    file under /lib/modules against the image's list
 *    (/etc/regoggles/module-versions) — a hot-deployed .ko in the overlay is
 *    exactly what hid the stale-module bug
 * consistent = every package of this repo carries the image version, every
 * running service carries its package's version and the image's build, and
 * every module on disk and loaded is the image's — i.e. the device runs one
 * image build and nothing was put on since (a stand-alone ipk update of the
 * same version counts as "after the image": the next image re-aligns it).
 * Read-only (viewer). */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <libubox/uloop.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

#include "sysd.h"

#define VERSION_FILE "/etc/regoggles_version"
#define OPKG_STATUS "/usr/lib/opkg/status"
#define SERVICE_DIR "/var/regoggles/version"
#define MODULE_VERSIONS "/etc/regoggles/module-versions"
#define MODULES_DIR "/lib/modules/"
#define MAX_PROBLEMS 48

static struct blob_buf b;
/* the packages this repo builds (packages/), by opkg name: all carry the
 * image version */
static const char *const our_packages[] = {
	"regoggles", "regogglesd", "regoggles-sysd", "regoggles-camerad",
	"regoggles-sensord", "regoggles-tofd", "regoggles-otad", "regoggles-audiod",
	"regoggles-inputd", "regoggles-iod", "regoggles-webrtcd", "media-pipeline",
	"regoggles-console", "regoggles-console-debug",
};
/* the packages with a daemon that publishes its build; for the others
 * (SDK, media-pipeline — a process camerad spawns) only the package
 * version applies */
static const char *const services[] = {
	"regogglesd", "regoggles-sysd", "regoggles-camerad", "regoggles-sensord",
	"regoggles-tofd", "regoggles-otad", "regoggles-audiod", "regoggles-inputd",
	"regoggles-iod", "regoggles-webrtcd",
};

static char problems[MAX_PROBLEMS][160];
static int n_problems;

static void problem(const char *fmt, ...)
{
	va_list ap;

	if (n_problems >= MAX_PROBLEMS)
		return;
	va_start(ap, fmt);
	vsnprintf(problems[n_problems++], sizeof(problems[0]), fmt, ap);
	va_end(ap);
}

/* " regoggles\n" -> "regoggles", in place (opkg status lines). Never format a
 * buffer into itself with snprintf: on this musl that yields "". */
static void trim(char *s)
{
	size_t lead = strspn(s, " \t");

	memmove(s, s + lead, strlen(s + lead) + 1);
	s[strcspn(s, " \t\r\n")] = '\0';
}

/* "0.0.3-1" -> "0.0.3": PKG_VERSION without PKG_RELEASE */
static void base_version(const char *pkg_version, char *out, size_t len)
{
	const char *dash = strrchr(pkg_version, '-');

	if (dash && dash != pkg_version)
		snprintf(out, len, "%.*s", (int)(dash - pkg_version), pkg_version);
	else
		snprintf(out, len, "%s", pkg_version);
}

struct pkg {
	char name[64];
	char version[32];   /* version-release */
	int installed;      /* 0: opkg removed it and kept the paragraph */
};

static int packages_read(struct pkg *pkgs, int max)
{
	FILE *f = fopen(OPKG_STATUS, "r");
	char line[256];
	int n = 0;
	struct pkg cur;
	int installed = 0, have = 0;

	if (!f)
		return 0;
	memset(&cur, 0, sizeof(cur));
	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '\n' || line[0] == '\0') {
			if (have && n < max) {
				cur.installed = installed;
				pkgs[n++] = cur;
			}
			memset(&cur, 0, sizeof(cur));
			have = installed = 0;
			continue;
		}
		if (!strncmp(line, "Package:", 8)) {
			snprintf(cur.name, sizeof(cur.name), "%s", line + 8);
			trim(cur.name);
			have = 1;
		} else if (!strncmp(line, "Version:", 8)) {
			snprintf(cur.version, sizeof(cur.version), "%s", line + 8);
			trim(cur.version);
		} else if (!strncmp(line, "Status:", 7)) {
			installed = strstr(line, " installed") != NULL;
		}
	}
	if (have && n < max) {
		cur.installed = installed;
		pkgs[n++] = cur;
	}
	fclose(f);
	return n;
}

static const struct pkg *package_find(const struct pkg *pkgs, int n, const char *name)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(pkgs[i].name, name))
			return &pkgs[i];
	return NULL;
}

static int is_service(const char *name)
{
	for (size_t j = 0; j < ARRAY_SIZE(services); j++)
		if (!strcmp(services[j], name))
			return 1;
	return 0;
}

/* /var/regoggles/version/<name>: "<version> <build> <commit> <dirty> <exe> <pid>" */
struct service {
	char version[32], build[32], commit[32];
	int pid;
};

static int service_read(const char *name, struct service *s)
{
	char path[160];
	char dirty[4], exe[128];
	FILE *f;

	s->pid = 0;
	snprintf(path, sizeof(path), "%s/%s", SERVICE_DIR, name);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%31s %31s %31s %3s %127s %d", s->version, s->build,
		   s->commit, dirty, exe, &s->pid) < 4) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return 0;
}

/* the pid of a package's daemon, 0 when it is not running: the C daemons run
 * as /usr/sbin/<package>, regogglesd as "python3 -m regogglesd". Among the
 * processes that match (tofd forks a child with the same exe) the one whose
 * publish record carries its pid wins; a match without a live record is still
 * returned, so "running but published nothing" is reported, not hidden. */
static int service_pid(const char *name)
{
	char path[96], exe[192], cmd[512];
	const char *base;
	ssize_t n;
	int pid = 0, first = 0;
	struct dirent *e;
	DIR *d = opendir("/proc");

	if (!d)
		return 0;
	while ((e = readdir(d)) != NULL) {
		int id = atoi(e->d_name);
		int hit = 0;
		FILE *f;
		size_t len, a1;

		if (id <= 0)
			continue;
		snprintf(path, sizeof(path), "/proc/%d/exe", id);
		n = readlink(path, exe, sizeof(exe) - 1);
		if (n <= 0)
			continue;
		exe[n] = '\0';
		/* a daemon whose file opkg replaced meanwhile: "/usr/sbin/x (deleted)" */
		if (n > 10 && !strcmp(exe + n - 10, " (deleted)"))
			exe[n - 10] = '\0';
		if (!strcmp(name, "regogglesd")) {
			/* argv[1] == "-m" && argv[2] == "regogglesd" */
			snprintf(path, sizeof(path), "/proc/%d/cmdline", id);
			f = fopen(path, "rb");
			if (!f)
				continue;
			len = fread(cmd, 1, sizeof(cmd) - 1, f);
			fclose(f);
			cmd[len] = '\0';
			a1 = strlen(cmd) + 1;
			hit = a1 + 3 < len && !strcmp(cmd + a1, "-m")
			      && !strcmp(cmd + a1 + 3, "regogglesd");
		} else {
			base = strrchr(exe, '/');
			base = base ? base + 1 : exe;
			hit = !strcmp(base, name);
		}
		if (!hit)
			continue;
		if (!first)
			first = id;
		{
			struct service live;

			if (service_read(name, &live) == 0 && live.pid == id) {
				pid = id;
				break;
			}
		}
	}
	closedir(d);
	return pid ?: first;
}

/* the srcversion compiled into a .ko: the "srcversion=" string of its
 * .modinfo section (busybox has no modinfo) */
static void ko_srcversion(const char *path, char *out, size_t len)
{
	FILE *f = fopen(path, "rb");
	char *buf;
	long size;

	out[0] = '\0';
	if (!f)
		return;
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size <= 0 || size > 16 * 1024 * 1024) {
		fclose(f);
		return;
	}
	buf = malloc(size);
	if (!buf || fread(buf, 1, size, f) != (size_t)size) {
		free(buf);
		fclose(f);
		return;
	}
	fclose(f);
	for (long i = 0; i + 11 < size; i++) {
		if (buf[i] == 's' && !memcmp(buf + i, "srcversion=", 11)) {
			size_t n = strnlen(buf + i + 11, (size_t)(size - i - 11) < 64 ?
				     (size_t)(size - i - 11) : 64);

			snprintf(out, len, "%.*s", (int)n, buf + i + 11);
			break;
		}
	}
	free(buf);
}

/* the version the image ships for a chip ("wq"), from the manifest setup.sh
 * writes from firmware-bundle/; -1 when the image ships none for it */
static int bundled_version(const char *target, char *out, size_t len)
{
	FILE *f = fopen("/etc/regoggles/bundled-firmware", "r");
	char line[320];

	out[0] = '\0';
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char tgt[12], ver[32];

		if (sscanf(line, "%11s %31s", tgt, ver) == 2 && !strcmp(tgt, target)) {
			snprintf(out, len, "%s", ver);
			break;
		}
	}
	fclose(f);
	return out[0] ? 0 : -1;
}

/* one of our packages against the image and against what runs: 1 = the
 * image's version is installed and is what runs (the problems say why not) */
static int service_match(const char *name, const struct pkg *pk, const char *version,
			 const char *build, struct service *sv, int *pid)
{
	char base[32] = "";
	int match = 1;

	sv->pid = 0;
	sv->version[0] = sv->build[0] = sv->commit[0] = '\0';
	base_version(pk->version, base, sizeof(base));
	if (strcmp(base, version) != 0) {
		match = 0;
		problem("%s %s is not the image version %s", name, pk->version, version);
	}
	*pid = is_service(name) ? service_pid(name) : 0;
	if (*pid <= 0)
		return match;
	if (service_read(name, sv) != 0 || sv->pid != *pid) {
		match = 0;
		problem("%s (pid %d) runs a binary that published no build: one without the version stamp",
			name, *pid);
		sv->version[0] = sv->build[0] = sv->commit[0] = '\0';
	} else if (strcmp(sv->version, base) != 0) {
		match = 0;
		problem("%s running %s but package %s: restart it", name, sv->version,
			pk->version);
	} else if (build[0] && strcmp(sv->build, build) != 0) {
		match = 0;
		problem("%s running build %s, image build %s: put on after the image (ipk or hot deploy)",
			name, sv->build, build);
	}
	return match;
}

/* one kernel module: the file on disk and the loaded srcversion against the
 * image's list; loaded / ondisk get what was found */
static int module_match(const char *name, const char *image, const char *uts,
			char *loaded, char *ondisk, size_t len)
{
	char path[256], sysf[160];
	int match = 1;

	snprintf(path, sizeof(path), "%s%s/%s.ko", MODULES_DIR, uts, name);
	ko_srcversion(path, ondisk, len);
	/* /sys/module spells '-' as '_' (samd21-bridge -> samd21_bridge) */
	snprintf(sysf, sizeof(sysf), "/sys/module/%s/srcversion", name);
	for (char *p = sysf + sizeof("/sys/module/") - 1; *p && *p != '/'; p++)
		if (*p == '-')
			*p = '_';
	sysd_read_line(sysf, loaded, len, "");
	if (ondisk[0] && strcmp(ondisk, image) != 0) {
		match = 0;
		problem("kernel module %s on disk is not the image's (overlay or hot deploy)",
			name);
	}
	if (loaded[0] && strcmp(loaded, image) != 0) {
		match = 0;
		problem("kernel module %s loaded is not the image's: reboot", name);
	}
	return match;
}

/* ── the image's own files ───────────────────────────────────────────
 * the running slot's rootfs (squashfs), mounted read-only for a look */
#define OVERLAY_UPPER "/overlay/upper"
#define IMAGE_RO "/mnt/.image-ro"

static int image_mount(void)
{
	const char *slot = active_slot();
	char dev[64];

	mkdir(IMAGE_RO, 0755);
	snprintf(dev, sizeof(dev), "/dev/by-name/rootfs%s", slot && slot[0] ? slot : "A");
	if (mount(dev, IMAGE_RO, "squashfs", MS_RDONLY, NULL) != 0) {
		umount(IMAGE_RO);
		rmdir(IMAGE_RO);
		return -1;
	}
	return 0;
}

static void image_umount(void)
{
	umount(IMAGE_RO);
	rmdir(IMAGE_RO);
}

static char *slurp(const char *path)
{
	FILE *f = fopen(path, "r");
	char *buf = NULL;
	long n;

	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = malloc((size_t)n + 1);
	if (buf) {
		n = (long)fread(buf, 1, (size_t)n, f);
		buf[n] = '\0';
	}
	fclose(f);
	return buf;
}

/* the "Package: <name>" paragraph of an opkg status text (*len bytes), or NULL */
static const char *paragraph(const char *text, const char *name, size_t *len)
{
	size_t n = strlen(name);
	const char *p = text;

	while (*p) {
		const char *end = strstr(p, "\n\n");

		if (!strncmp(p, "Package: ", 9) && !strncmp(p + 9, name, n) &&
		    (p[9 + n] == '\n' || p[9 + n] == '\0')) {
			*len = end ? (size_t)(end - p) + 2 : strlen(p);
			return p;
		}
		if (!end)
			return NULL;
		p = end + 2;
	}
	return NULL;
}

/* the name a "Package: <name>" paragraph starts with (p behind the label) */
static void paragraph_name(const char *p, char *name, size_t len)
{
	size_t n = strcspn(p, "\n");

	if (n > len - 1)
		n = len - 1;
	memcpy(name, p, n);
	name[n] = '\0';
}

/* the image's opkg ledger, read once: the running slot's image does not
 * change before a reboot */
static const char *image_ledger(void)
{
	static char *text;

	if (!text && image_mount() == 0) {
		text = slurp(IMAGE_RO OPKG_STATUS);
		image_umount();
	}
	return text;
}

/* the image ships this package but the installed ledger has it no more */
static int removed_after_image(const char *name)
{
	size_t plen;
	const char *ledger = image_ledger();

	return ledger && paragraph(ledger, name, &plen) != NULL;
}

static void sys_versions_emit(struct blob_buf *b, const struct pkg *pkgs, int npkgs,
			     const char *version, const char *build, const char *commit,
			     int dirty, const char *branch, const char *uts)
{
	void *services_arr, *modules_arr, *packages_arr, *problems_arr, *t;
	FILE *f;

	t = blobmsg_open_table(b, "image");
	blobmsg_add_string(b, "version", version);
	blobmsg_add_string(b, "build", build);
	blobmsg_add_string(b, "commit", commit);
	blobmsg_add_u8(b, "dirty", dirty);
	blobmsg_add_string(b, "branch", branch);
	blobmsg_close_table(b, t);
	blobmsg_add_string(b, "kernel", uts);
	blobmsg_add_string(b, "slot", active_slot());

	/* our packages: installed version, what is running, both the image's? */
	services_arr = blobmsg_open_array(b, "services");
	for (size_t i = 0; i < ARRAY_SIZE(our_packages); i++) {
		const char *name = our_packages[i];
		const struct pkg *pk = package_find(pkgs, npkgs, name);
		struct service sv;
		char base[32] = "";
		int match, pid;

		if (!pk || !pk->installed) {
			/* opkg drops the paragraph of a removed package (or keeps it with
			 * another Status); the image's ledger still knows it */
			if (!removed_after_image(name))
				continue;   /* not in this image */
			problem("%s was removed after the image: put it back", name);
			pid = is_service(name) ? service_pid(name) : 0;
			t = blobmsg_open_table(b, "");
			blobmsg_add_string(b, "name", name);
			blobmsg_add_u8(b, "running", pid > 0);
			blobmsg_add_u32(b, "running_pid", pid > 0 ? pid : 0);
			blobmsg_add_u8(b, "match", false);
			blobmsg_close_table(b, t);
			continue;
		}
		match = service_match(name, pk, version, build, &sv, &pid);
		base_version(pk->version, base, sizeof(base));
		t = blobmsg_open_table(b, "");
		blobmsg_add_string(b, "name", name);
		blobmsg_add_string(b, "package_version", pk->version);
		blobmsg_add_string(b, "version", base);
		blobmsg_add_u8(b, "running", pid > 0);
		if (pid > 0) {
			blobmsg_add_u32(b, "running_pid", pid);
			blobmsg_add_string(b, "running_version", sv.version);
			blobmsg_add_string(b, "running_build", sv.build);
			blobmsg_add_string(b, "running_commit", sv.commit);
		}
		blobmsg_add_u8(b, "match", match);
		blobmsg_close_table(b, t);
	}
	blobmsg_close_array(b, services_arr);

	/* kernel modules: loaded (/sys/module) and on disk against the image */
	modules_arr = blobmsg_open_array(b, "modules");
	f = fopen(MODULE_VERSIONS, "r");
	if (f) {
		char line[256];

		while (fgets(line, sizeof(line), f)) {
			char name[80], image[80];
			char loaded[80] = "", ondisk[80] = "";
			int match;

			if (sscanf(line, "%79s %79s", name, image) != 2)
				continue;
			match = module_match(name, image, uts, loaded, ondisk, sizeof(loaded));
			t = blobmsg_open_table(b, "");
			blobmsg_add_string(b, "name", name);
			blobmsg_add_string(b, "image", image);
			blobmsg_add_string(b, "loaded", loaded);
			blobmsg_add_string(b, "file", ondisk);
			blobmsg_add_u8(b, "match", match);
			blobmsg_close_table(b, t);
		}
		fclose(f);
	}
	blobmsg_close_array(b, modules_arr);

	/* every installed package, for the report */
	packages_arr = blobmsg_open_array(b, "packages");
	for (int i = 0; i < npkgs; i++) {
		if (!pkgs[i].installed)
			continue;
		t = blobmsg_open_table(b, "");
		blobmsg_add_string(b, "name", pkgs[i].name);
		blobmsg_add_string(b, "version", pkgs[i].version);
		blobmsg_close_table(b, t);
	}
	blobmsg_close_array(b, packages_arr);

	/* companion firmware, one round trip (absent when it does not answer) */
	{
		unsigned proto, fw;

		if (sysd_companion_fw(&proto, &fw) == 0) {
			const char *chip_id = sysd_companion_chip_id();
			char bundled[32] = "";
			char fws[16];

			t = blobmsg_open_table(b, "companion");

			snprintf(fws, sizeof(fws), "%u", fw);   /* same text form as bundled_fw */
			blobmsg_add_u32(b, "proto", proto);
			blobmsg_add_string(b, "fw", fws);
			if (chip_id)
				blobmsg_add_string(b, "chip_id", chip_id);
			/* the image ships a companion firmware: another version is one
			 * ota.wq.install away */
			if (bundled_version("wq", bundled, sizeof(bundled)) == 0) {
				int other = (unsigned)strtoul(bundled, NULL, 10) != fw;

				blobmsg_add_string(b, "bundled_fw", bundled);
				blobmsg_add_u8(b, "update_available", other);
				if (other)
					problem("companion firmware %u is not the image's %s: ota.wq.install with the bundled image",
						fw, bundled);
			}
			blobmsg_close_table(b, t);
		}
	}

	/* camera-2 bridge firmware (PY32): the bridge driver reports it; the
	 * image may ship one for it like it does for the companion */
	{
		FILE *f = fopen("/sys/bus/i2c/devices/1-0011/fw_state", "r");
		char line[256], ver[16] = "", build[16] = "";

		if (f && fgets(line, sizeof line, f))
			sscanf(line, "version=%15s build=%15s", ver, build);
		if (f)
			fclose(f);
		if (ver[0]) {
			char bundled[32] = "";

			t = blobmsg_open_table(b, "py32");
			const char *chip_id = sysd_py32_chip_id();

			blobmsg_add_string(b, "fw", ver);
			blobmsg_add_string(b, "build", build);
			if (chip_id)
				blobmsg_add_string(b, "chip_id", chip_id);
			blobmsg_add_u8(b, "trial", strstr(line, "trial=1") != NULL);
			if (bundled_version("py32", bundled, sizeof(bundled)) == 0) {
				int other = strcmp(bundled, ver) != 0;

				blobmsg_add_string(b, "bundled_fw", bundled);
				blobmsg_add_u8(b, "update_available", other);
				if (other)
					problem("camera-2 bridge firmware %s is not the image's %s: ota.py32.install with the bundled image",
						ver, bundled);
			}
			blobmsg_close_table(b, t);
		}
	}

	/* IO module firmware (SAMD21): the bridge driver caches its build; the
	 * image ships the module's firmware package of one build (samd21) */
	{
		char line[64], build[16] = "";

		sysd_read_line("/sys/bus/i2c/devices/1-0021/build_id", line, sizeof(line), "");
		if (sscanf(line, "%15s", build) == 1) {
			char bundled[32] = "";

			t = blobmsg_open_table(b, "samd21");
			blobmsg_add_string(b, "build", build);
			if (bundled_version("samd21", bundled, sizeof(bundled)) == 0) {
				int other = strcmp(bundled, build) != 0;

				blobmsg_add_string(b, "bundled_fw", bundled);
				blobmsg_add_u8(b, "update_available", other);
				if (other)
					problem("IO module firmware %s is not the image's %s: ota.samd21.install with the bundled package",
						build, bundled);
			}
			blobmsg_close_table(b, t);
		}
	}


	problems_arr = blobmsg_open_array(b, "problems");
	for (int i = 0; i < n_problems; i++)
		blobmsg_add_string(b, "", problems[i]);
	blobmsg_close_array(b, problems_arr);
	blobmsg_add_u8(b, "consistent", n_problems == 0);
}

int sys_versions(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct pkg pkgs[128];
	char version[32] = "", build[32] = "", commit[32] = "", dirty[4] = "", branch[32] = "";
	char uts[64] = "";
	int npkgs;
	FILE *f;

	env_key(VERSION_FILE, "REGOOGLES_VERSION", version, sizeof(version), "unknown");
	env_key(VERSION_FILE, "REGOOGLES_BUILD_DATE", build, sizeof(build), "");
	env_key(VERSION_FILE, "REGOOGLES_GIT_HASH", commit, sizeof(commit), "");
	env_key(VERSION_FILE, "REGOOGLES_GIT_DIRTY", dirty, sizeof(dirty), "");
	env_key(VERSION_FILE, "REGOOGLES_GIT_BRANCH", branch, sizeof(branch), "");
	f = fopen("/proc/sys/kernel/osrelease", "r");
	if (f) {
		if (fscanf(f, "%63s", uts) != 1)
			uts[0] = '\0';
		fclose(f);
	}
	npkgs = packages_read(pkgs, 128);
	n_problems = 0;
	blob_buf_init(&b, 0);
	sys_versions_emit(&b, pkgs, npkgs, version, build, commit, dirty[0] == '1', branch, uts);
	return ubus_send_reply(c, req, b.head);
}

/* ── sys.versions.repair ─────────────────────────────────────────────
 * {names?: [service or module], confirm?: true}
 * Put the image's files back for the items sys.versions calls inconsistent,
 * and touch nothing else. A package: every file of its opkg list that the
 * overlay holds a copy of is removed from the overlay, so the image's file
 * underneath is in effect again, and its paragraph of the opkg ledger goes
 * back to the image's. A kernel module: the overlay's .ko. Settings —
 * everything outside those lists — stay. Without {confirm:true} the reply is
 * the plan. The device then reboots: a removed file stays reachable by name
 * while a process still runs it, and a loaded module cannot be swapped.
 * Admin-only. */
#define MAX_REPAIR_ITEMS 32

enum { RP_NAMES, RP_CONFIRM, __RP_MAX };
const struct blobmsg_policy sys_versions_repair_policy[__RP_MAX] = {
	[RP_NAMES] = { .name = "names", .type = BLOBMSG_TYPE_ARRAY },
	[RP_CONFIRM] = { .name = "confirm", .type = BLOBMSG_TYPE_BOOL },
};

/* what the overlay holds at a path: 0 nothing, 1 a whiteout (a character
 * device 0:0: it hides the image's file), 2 a copy of a file or a link */
static int upper_entry(const char *path)
{
	char up[PATH_MAX];
	struct stat st;

	if (path[0] != '/' || strstr(path, "..") || strlen(path) >= 200)
		return 0;
	snprintf(up, sizeof(up), OVERLAY_UPPER "%s", path);
	if (lstat(up, &st) != 0)
		return 0;
	if (S_ISCHR(st.st_mode) && st.st_rdev == 0)
		return 1;
	return S_ISREG(st.st_mode) || S_ISLNK(st.st_mode) ? 2 : 0;
}

static int image_has(const char *path)
{
	char image[PATH_MAX];

	snprintf(image, sizeof(image), IMAGE_RO "%s", path);
	return access(image, F_OK) == 0;
}

/* a file the image does not have is a leftover of a newer package only under
 * a program tree; elsewhere it is a setting and stays */
static int program_path(const char *path)
{
	return !strncmp(path, "/usr/", 5) || !strncmp(path, "/lib/", 5) ||
	       !strncmp(path, "/bin/", 5) || !strncmp(path, "/sbin/", 6) ||
	       !strncmp(path, "/etc/init.d/", 12);
}

/* the overlay's entry stands in for the image's file, or is such a leftover */
static int upper_shadow(const char *path)
{
	int kind = upper_entry(path);

	return kind == 1 || (kind == 2 && (image_has(path) || program_path(path)));
}

/* remove the overlay's copy, so the image's file is the one in effect */
static int upper_drop(const char *path)
{
	char up[PATH_MAX];

	if (!upper_shadow(path))
		return 0;
	snprintf(up, sizeof(up), OVERLAY_UPPER "%s", path);
	if (unlink(up) != 0)
		return 0;
	/* and the directories it needed, as long as nothing else is in them */
	for (int i = 0; i < 4; i++) {
		char *slash = strrchr(up, '/');

		if (!slash || slash - up < (long)sizeof(OVERLAY_UPPER) + 1)
			break;
		*slash = '\0';
		if (rmdir(up) != 0)
			break;
	}
	return 1;
}

/* the next paragraph of an opkg ledger (and its length), NULL at the end */
static const char *next_paragraph(const char *p, size_t *len)
{
	const char *end;

	if (!*p)
		return NULL;
	end = strstr(p, "\n\n");
	*len = end ? (size_t)(end - p) : strlen(p);
	return p;
}

/* "name|version|status" of a ledger paragraph; 0 when it names no package */
static int ledger_key(const char *p, size_t len, char *key, size_t size)
{
	char name[64] = "", ver[32] = "", st[48] = "";

	while (len) {
		size_t l = strcspn(p, "\n");

		if (l > len)
			l = len;
		if (l >= 10 && !strncmp(p, "Package: ", 9))
			snprintf(name, sizeof(name), "%.*s", (int)(l - 9), p + 9);
		else if (l >= 10 && !strncmp(p, "Version: ", 9))
			snprintf(ver, sizeof(ver), "%.*s", (int)(l - 9), p + 9);
		else if (l >= 9 && !strncmp(p, "Status: ", 8))
			snprintf(st, sizeof(st), "%.*s", (int)(l - 8), p + 8);
		if (l == len)
			break;
		p += l + 1;
		len -= l + 1;
	}
	if (!name[0])
		return 0;
	if (!strncmp(ver, "(null)", 6))  /* opkg's spelling of an empty upstream version */
		memmove(ver, ver + 6, strlen(ver + 6) + 1);
	snprintf(key, size, "%s|%s|%s", name, ver, st);
	return 1;
}

/* every package one ledger knows (opkg rewrites its own short form: another
 * order, fewer fields), the other knows the same way */
static int ledger_covered(const char *part, const char *whole)
{
	const char *p = part, *q;
	size_t plen, qlen;
	char pk[160], wk[160];

	while ((p = next_paragraph(p, &plen))) {
		int last = !p[plen], found = 0;

		if (ledger_key(p, plen, pk, sizeof(pk))) {
			for (q = whole; (q = next_paragraph(q, &qlen)); ) {
				int wlast = !q[qlen];

				if (ledger_key(q, qlen, wk, sizeof(wk)) && !strcmp(pk, wk)) {
					found = 1;
					break;
				}
				if (wlast)
					break;
				q += qlen + 2;
			}
			if (!found)
				return 0;
		}
		if (last)
			break;
		p += plen + 2;
	}
	return 1;
}

/* the overlay's opkg ledger: the package's paragraph as the image has it,
 * where the image has it. 1 = it was seen to */
static int ledger_restore(const char *name, const char *img_status)
{
	char up[96], tmp[104], prev[64] = "";
	char *upp, *res;
	const char *para, *mine, *anchor = NULL, *p;
	size_t plen = 0, mlen = 0, alen = 0, o = 0;
	FILE *f;

	para = paragraph(img_status, name, &plen);
	if (!para)
		return 0;
	snprintf(up, sizeof(up), OVERLAY_UPPER OPKG_STATUS);
	upp = slurp(up);
	if (!upp)
		return 0;                   /* the image's ledger is in effect */
	mine = paragraph(upp, name, &mlen);
	/* a package the ledger lost goes behind the one the image lists before it */
	for (p = img_status; *p && p != para; ) {
		const char *end = strstr(p, "\n\n");

		if (!strncmp(p, "Package: ", 9))
			paragraph_name(p + 9, prev, sizeof(prev));
		if (!end)
			break;
		p = end + 2;
	}
	if (!mine && prev[0])
		anchor = paragraph(upp, prev, &alen);
	res = malloc(strlen(upp) + plen + 8);
	if (!res) {
		free(upp);
		return 0;
	}
	if (mine) {
		o = mine - upp;
		memcpy(res, upp, o);
		memcpy(res + o, para, plen);
		o += plen;
		strcpy(res + o, mine + mlen);
	} else if (anchor) {
		o = anchor - upp + alen;
		memcpy(res, upp, o);
		memcpy(res + o, para, plen);
		o += plen;
		strcpy(res + o, upp + o);
	} else if (!prev[0]) {          /* the image lists it first */
		memcpy(res, para, plen);
		o = plen;
		strcpy(res + o, upp);
	} else {                       /* last in the image: last here */
		o = strlen(upp);
		memcpy(res, upp, o);
		if (o && res[o - 1] != '\n')
			res[o++] = '\n';
		if (o > 1 && res[o - 2] != '\n')
			res[o++] = '\n';
		memcpy(res + o, para, plen);
		o += plen;
		res[o] = '\0';
	}
	if (!strcmp(res, img_status) || ledger_covered(res, img_status)) {
		unlink(up);                /* the image's ledger says all of it */
		free(res);
	} else {
		snprintf(tmp, sizeof(tmp), "%s.regoggles", up);
		f = fopen(tmp, "w");
		if (f) {
			fputs(res, f);
			fclose(f);
			rename(tmp, up);
		}
		free(res);
	}
	free(upp);
	return 1;
}

/* a line of an opkg file list: the path, with its leading slash (older
 * opkg writes them without) */
static void list_path(char *line, char *path, size_t len)
{
	line += strspn(line, " \t");
	line[strcspn(line, " \t\r\n")] = '\0';
	if (line[0] == '/')
		snprintf(path, len, "%.500s", line);
	else
		snprintf(path, len, "/%.500s", line);
}

static const char *const info_files[] = { "control", "list", "postinst", "prerm", "preinst", "conffiles" };

/* the overlay's copies of a package's files: counted, or removed (act) */
static int repair_package(const char *name, int act, const char *img_status)
{
	char list[172], line[512], path[512];
	size_t plen = 0;
	FILE *f;
	int n = 0;

	/* the image's package: its files that the overlay holds a copy of */
	snprintf(list, sizeof(list), IMAGE_RO "/usr/lib/opkg/info/%.63s.list", name);
	f = fopen(list, "r");
	while (f && fgets(line, sizeof(line), f)) {
		list_path(line, path, sizeof(path));
		if (!path[1] || !upper_shadow(path))
			continue;
		if (act)
			upper_drop(path);
		n++;
	}
	if (f)
		fclose(f);
	/* the installed package may own files the image does not: they go too */
	snprintf(list, sizeof(list), OVERLAY_UPPER "/usr/lib/opkg/info/%.63s.list", name);
	f = fopen(list, "r");
	while (f && fgets(line, sizeof(line), f)) {
		list_path(line, path, sizeof(path));
		if (!path[1] || image_has(path) || !program_path(path) || upper_entry(path) != 2)
			continue;
		if (act)
			upper_drop(path);
		n++;
	}
	if (f)
		fclose(f);
	/* the package's own opkg bookkeeping: a copy or a whiteout, both go */
	for (size_t k = 0; k < ARRAY_SIZE(info_files); k++) {
		snprintf(path, sizeof(path), "/usr/lib/opkg/info/%.63s.%s", name, info_files[k]);
		n += act ? upper_drop(path) : !!upper_shadow(path);
	}
	if (act)
		ledger_restore(name, paragraph(img_status, name, &plen) ? img_status : NULL);
	return n;
}

static int asked_for(char asked[][64], int n, const char *name)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(asked[i], name))
			return 1;
	return n == 0;
}

static struct uloop_timeout repair_reboot_to;

static void repair_reboot_cb(struct uloop_timeout *t)
{
	(void)t;
	sync();
	reboot(RB_AUTOBOOT);
}

int sys_versions_repair(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__RP_MAX], *cur;
	struct pkg pkgs[128];
	struct { char name[64], kind[8]; } bad[MAX_REPAIR_ITEMS];
	char asked[MAX_REPAIR_ITEMS][64];
	char version[32] = "", build[32] = "", uts[64] = "", line[512];
	const char *img_status;
	int npkgs, rem, hdr, nbad = 0, nasked = 0, confirm, found;
	FILE *f;
	void *t;

	blobmsg_parse(sys_versions_repair_policy, __RP_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[RP_NAMES])
		blobmsg_for_each_attr(cur, tb[RP_NAMES], rem) {
			if (blobmsg_type(cur) != BLOBMSG_TYPE_STRING || nasked >= MAX_REPAIR_ITEMS)
				return UBUS_STATUS_INVALID_ARGUMENT;
			snprintf(asked[nasked++], sizeof(asked[0]), "%.63s", blobmsg_get_string(cur));
		}
	confirm = tb[RP_CONFIRM] && blobmsg_get_u8(tb[RP_CONFIRM]);

	env_key(VERSION_FILE, "REGOOGLES_VERSION", version, sizeof(version), "unknown");
	env_key(VERSION_FILE, "REGOOGLES_BUILD_DATE", build, sizeof(build), "");
	sysd_read_line("/proc/sys/kernel/osrelease", uts, sizeof(uts), "");
	npkgs = packages_read(pkgs, 128);
	n_problems = 0;

	img_status = image_ledger();  /* NULL: the running slot's rootfs cannot be read */
	if (!img_status || image_mount() != 0)
		return UBUS_STATUS_NOT_FOUND;

	/* what is inconsistent now — the same verdicts sys.versions reports */
	for (size_t i = 0; i < ARRAY_SIZE(our_packages) && nbad < MAX_REPAIR_ITEMS; i++) {
		const struct pkg *pk = package_find(pkgs, npkgs, our_packages[i]);
		struct service sv;
		size_t plen;
		int pid;

		if (!pk || !pk->installed) {
			if (!removed_after_image(our_packages[i]))
				continue;   /* not in this image */
		} else {
			if (service_match(our_packages[i], pk, version, build, &sv, &pid))
				continue;
			if (!paragraph(img_status, our_packages[i], &plen))
				continue;   /* installed after the image: no image version to go to */
		}
		snprintf(bad[nbad].name, sizeof(bad[0].name), "%.63s", our_packages[i]);
		snprintf(bad[nbad].kind, 8, "service");
		nbad++;
	}
	f = fopen(MODULE_VERSIONS, "r");
	if (f) {
		while (fgets(line, sizeof(line), f) && nbad < MAX_REPAIR_ITEMS) {
			char mname[80], mimage[80], loaded[80], ondisk[80];

			if (sscanf(line, "%79s %79s", mname, mimage) != 2)
				continue;
			if (module_match(mname, mimage, uts, loaded, ondisk, sizeof(loaded)))
				continue;
			snprintf(bad[nbad].name, sizeof(bad[0].name), "%.63s", mname);
			snprintf(bad[nbad].kind, 8, "module");
			nbad++;
		}
		fclose(f);
	}
	for (int i = 0; i < nasked; i++) {
		found = 0;
		for (int k = 0; k < nbad && !found; k++)
			found = !strcmp(bad[k].name, asked[i]);
		if (!found) {
			image_umount();
			return UBUS_STATUS_INVALID_ARGUMENT;   /* only an inconsistent item can be repaired */
		}
	}

	blob_buf_init(&b, 0);
	hdr = blobmsg_open_array(&b, "items");
	for (int k = 0; k < nbad; k++) {
		int n;

		if (!asked_for(asked, nasked, bad[k].name))
			continue;
		if (!strcmp(bad[k].kind, "module")) {
			char path[256];

			snprintf(path, sizeof(path), "%s%s/%.63s.ko", MODULES_DIR, uts, bad[k].name);
			n = confirm ? upper_drop(path) : !!upper_shadow(path);
		} else {
			n = repair_package(bad[k].name, confirm, img_status);
		}
		t = blobmsg_open_table(&b, "");
		blobmsg_add_string(&b, "name", bad[k].name);
		blobmsg_add_string(&b, "kind", bad[k].kind);
		blobmsg_add_u32(&b, "files", n);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, hdr);
	image_umount();

	if (!confirm) {
		blobmsg_add_u8(&b, "confirm", false);
		return ubus_send_reply(c, req, b.head);
	}
	sync();
	blobmsg_add_u8(&b, "reboot", true);
	repair_reboot_to.cb = repair_reboot_cb;
	uloop_timeout_set(&repair_reboot_to, 1500);
	return ubus_send_reply(c, req, b.head);
}
