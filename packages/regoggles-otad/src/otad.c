/* otad — reGoggles V881 OTA service.
 * Registers ubus object regoggles.ota (contract: docs/api/objects/ota.md).
 *
 * otad is a SUPERVISOR over SWUpdate — it does NOT write partitions.
 * It reads the active slot, invokes swupdate with the correct -e
 * parameter (now_A_next_B / now_B_next_A), monitors progress, and
 * reports status via ubus. SWUpdate handles image verification,
 * partition writing, and U-Boot env switching.
 *
 * Ported 2026-11-16 to the app baseline: this image has no
 * swupdate_cmd.sh, so otad drives /sbin/swupdate directly (the exact
 * invocation board-verified in the 2026-11-16 OTA note), drops the
 * rtos-only target (the bundle has no rtos_* selections yet) and adds
 * a cold-env guard before any install.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <dirent.h>
#include <fcntl.h>
#include <ctype.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/reboot.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <regoggles_version.h>

#include "wq_ota.h"
#include "samd21_ota.h"
#include "py32_ota.h"
#include "mod_ota.h"

static struct ubus_context *ctx;
static struct blob_buf b;
static int boot_confirmed;
static int staged_reboot;
static int confirm_streak;
static struct uloop_timeout confirm_timer;

/* Install state. install.local replies IMMEDIATELY and the install runs in
 * a worker thread (ubus callers — and otad's own uloop — must never wait
 * out a 15-minute SWUpdate). The worker is the only writer once launched;
 * every field is read/written under install_lock. ota.progress events are
 * emitted from the main-loop timer on STATE CHANGE only (libubus contexts
 * are not thread-safe: the worker never touches ctx/b). */
static pthread_mutex_t install_lock = PTHREAD_MUTEX_INITIALIZER;
static int install_running = 0;
static int install_exit_code = -1;
static int install_pct = 0;
static unsigned int install_id = 0;	      /* monotonic per accepted install */
static char install_error[512] = "";
static char install_sha[65] = "";
static char install_path[512] = "";
static volatile pid_t install_child = -1; /* worker's swupdate tree (pgid) */
static volatile int install_cancel_req = 0;
/* last event snapshot (timer-side only) */
static unsigned int ev_id = 0;
static char ev_state[16] = "idle";
static int ev_pct = -1;

/* WQ firmware install: same shape (worker thread, timer-emitted events).
 * The WQ reset that activates a committed image power-cycles the board,
 * so the outcome is written to UDISK before the reset and read back at
 * the next start. */
#define WQ_OTA_MARK "/mnt/UDISK/regoggles-wqota"
static pthread_mutex_t wq_lock = PTHREAD_MUTEX_INITIALIZER;
static int wq_running = 0;
static int wq_resetting = 0;     /* committed, waiting to reset the WQ */
static int wq_exit = -1;         /* -1 none, 0 committed, 1 already, 2 failed */
static int wq_pct = 0;
static unsigned int wq_id = 0;
static char wq_stage[64] = "";
static char wq_error[256] = "";
static char wq_path[512] = "";
static volatile int wq_cancel_req = 0;
static unsigned int wq_ev_id = 0;
static char wq_ev_state[16] = "";
static int wq_ev_pct = -1;

/* SAMD21 module install: same shape (worker thread, timer-emitted
 * events). The module resets itself after ACTIVATE, so unlike the WQ
 * path there is no board power-cycle and no outcome mark: the next
 * ota.samd21.status query reads the slots straight off the module. */
static pthread_mutex_t samd21_lock = PTHREAD_MUTEX_INITIALIZER;
static int samd21_running = 0;
static int samd21_exit = -1;     /* -1 none, 0 done, 2 failed */
static int samd21_pct = 0;
static unsigned int samd21_id = 0;
static char samd21_stage[64] = "";
static char samd21_error[256] = "";
static char samd21_path[512] = "";
static volatile int samd21_cancel_req = 0;
static unsigned int samd21_ev_id = 0;
static char samd21_ev_state[16] = "";
static int samd21_ev_pct = -1;

static const char *samd21_state_str(void)
{
	if (samd21_running)
		return "installing";
	if (samd21_exit == 0)
		return "done";
	if (samd21_exit == 2)
		return "failed";
	return "idle";
}

static const char *wq_state_str(void)
{
	if (wq_running)
		return "installing";
	if (wq_exit == 0 || wq_exit == 1)
		return "done";
	if (wq_exit == 2)
		return "failed";
	return "idle";
}

static void wq_mark(const char *stage, const char *err)
{
	char tmp[96];
	snprintf(tmp, sizeof(tmp), "%s.tmp", WQ_OTA_MARK);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "stage %s\nid %u\nerror %s\n", stage, wq_id, err ? err : "");
	fclose(f);
	rename(tmp, WQ_OTA_MARK);
}

/* Last outcome, read back at the next start. */
static void wq_mark_load(void)
{
	char stage[24] = "", err[256] = "";
	unsigned int id = 0;
	FILE *f = fopen(WQ_OTA_MARK, "r");
	if (!f)
		return;
	char line[420];
	while (fgets(line, sizeof(line), f)) {
		char *nl = strpbrk(line, "\r\n");
		if (nl)
			*nl = '\0';
		if (!strncmp(line, "stage ", 6))
			snprintf(stage, sizeof(stage), "%s", line + 6);
		else if (!strncmp(line, "error ", 6))
			snprintf(err, sizeof(err), "%s", line + 6);
		else if (!strncmp(line, "id ", 3))
			id = (unsigned int)atoi(line + 3);
	}
	fclose(f);
	wq_id = id;
	snprintf(wq_error, sizeof(wq_error), "%s", err);
	if (!strcmp(stage, "failed")) {
		wq_exit = 2;
	} else if (!strcmp(stage, "done")) {
		wq_exit = strcmp(err, "already committed") == 0 ? 1 : 0;
	}
}

static const char *install_state_str(void);

enum { INSTALL_PATH, INSTALL_FORCE, INSTALL_TARGET, __INSTALL_MAX };
static const struct blobmsg_policy install_policy[] = {
	[INSTALL_PATH]   = { .name = "path",   .type = BLOBMSG_TYPE_STRING },
	[INSTALL_FORCE]  = { .name = "force",  .type = BLOBMSG_TYPE_INT8 },
	/* target: "slot" (default) — full A/B OTA into the inactive slot;
	 * env flips and the device reboots into the new slot. (The legacy
	 * "rtos" target returns when the bundle grows rtos_* selections.) */
	[INSTALL_TARGET] = { .name = "target", .type = BLOBMSG_TYPE_STRING },
};

/* ── helpers ─────────────────────────────────────────────────── */

static int run_cmd(const char *cmd, char *out, size_t len)
{
	FILE *p = popen(cmd, "r");
	if (!p) return -1;
	if (out && len > 0) {
		out[0] = '\0';
		if (fgets(out, len, p))
			out[strcspn(out, "\r\n")] = '\0';
	}
	int rc = pclose(p);
	return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

static int env_get(const char *name, char *out, size_t len)
{
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "fw_printenv %s 2>/dev/null", name);
	int rc = run_cmd(cmd, out, len);
	if (rc == 0 && out[0]) {
		char *eq = strchr(out, '=');
		if (eq) {
			memmove(out, eq + 1, strlen(eq + 1) + 1);
			return 0;
		}
	}
	return -1;
}

static int env_set(const char *name, const char *value)
{
	char cmd[512];
	snprintf(cmd, sizeof(cmd), "fw_setenv %s '%s' 2>/dev/null", name, value);
	return run_cmd(cmd, NULL, 0);
}

/* The slot this kernel actually runs from: /proc/cmdline's root=
 * (rootfsA = mmcblk0p6, rootfsB = mmcblk0p9, or /dev/by-name/rootfsX).
 * The U-Boot env's boot_partition is what otad used to trust; on 12-03 it
 * said A while the board ran B, so an install overwrote the running
 * rootfs (SQUASHFS errors on the live system). The cmdline is the truth;
 * 'A' when it cannot be read (single-slot or unknown). */
static int running_slot(void)
{
	char line[2048], *tok, *save;
	FILE *f = fopen("/proc/cmdline", "r");

	if (!f)
		return 'A';
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return 'A';
	}
	fclose(f);
	for (tok = strtok_r(line, " \n", &save); tok; tok = strtok_r(NULL, " \n", &save)) {
		if (strncmp(tok, "root=", 5))
			continue;
		if (strstr(tok, "mmcblk0p9") || strstr(tok, "rootfsB"))
			return 'B';
		if (strstr(tok, "mmcblk0p6") || strstr(tok, "rootfsA"))
			return 'A';
	}
	return 'A';
}

static int active_slot(void)
{
	char val[64];
	int run = running_slot();

	/* the env is consulted only to report a disagreement; the running
	 * slot decides */
	if (env_get("boot_partition", val, sizeof(val)) == 0) {
		int env = strstr(val, "bootB") ? 'B' : 'A';
		if (env != run)
			fprintf(stderr, "otad: env boot_partition=%c but the system runs from %c — using %c\n",
				env, run, run);
	}
	return run;
}

/* Point altbootcmd at the slot OPPOSITE `slot`. The U-Boot env cannot
 * branch (no Hush parser — verified on EVT2), so the bootlimit fallback
 * must be an unconditional script, and whoever writes the slot variables
 * maintains this pointer. */
static void set_altbootcmd(int slot)
{
	env_set("altbootcmd",
		slot == 'A' ? "run switch_to_B" : "run switch_to_A");
}

/* Cold-env immunity (board 2026-11-16): the first libubootenv write made
 * INSIDE the swupdate process can rebuild the whole env from compiled-in
 * defaults, wiping the switch scripts and boot args — and a pre-install
 * fw_setenv restore does NOT reliably prevent it. otad therefore treats
 * env.cfg as the base layer it controls: apply it via the (safe) CLI
 * before every install, and VERIFY + repair the flip after. */
#define ENV_CFG "/etc/regoggles/env.cfg"

static void env_apply_cfg(void)
{
	FILE *f = fopen(ENV_CFG, "r");
	if (!f)
		return;
	char line[1024];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!line[0] || line[0] == '#' || !strchr(line, '='))
			continue;
		char *eq = strchr(line, '=');
		*eq = '\0';
		env_set(line, eq + 1);
	}
	fclose(f);
}

/* Write the full slot-flip variable set for booting `slot`. */
static void set_slot_vars(int slot)
{
	const char *part = slot == 'A' ? "bootA" : "bootB";
	const char *root = slot == 'A' ? "rootfsA" : "rootfsB";
	const char *dev  = slot == 'A'
		? "/dev/by-name/rootfsA" : "/dev/by-name/rootfsB";
	const char *riscv = slot == 'A' ? "riscv0" : "riscv0-r";
	env_set("boot_partition", part);
	env_set("root_partition", root);
	env_set("mmc_root", dev);
	env_set("riscv_partition", riscv);
	set_altbootcmd(slot);
	env_set("upgrade_available", "1");
	env_set("bootcount", "0");
}

/* After a successful install: the env must point at `slot`. If the
 * in-process env write wiped everything (cold-env bug), re-apply the
 * base layer and the flip — via fw_setenv only. Returns 1 when a repair
 * was needed. */
static int env_verify_or_repair(int slot)
{
	char val[512];
	const char *want = slot == 'A' ? "bootA" : "bootB";
	if (env_get("boot_partition", val, sizeof(val)) == 0 &&
	    strcmp(val, want) == 0 &&
	    env_get("switch_to_A", val, sizeof(val)) == 0 &&
	    strstr(val, "enter_efex_to_B") != NULL &&
	    env_get("enter_efex_to_A", val, sizeof(val)) == 0)
		return 0;
	env_apply_cfg();
	set_slot_vars(slot);
	return 1;
}

/* Run cmd via /bin/sh with a hard timeout, capturing combined output.
 * The child gets its own session (process group) so the WHOLE tree —
 * swupdate_cmd.sh retries forever on a failing install — can be killed
 * on expiry or by ota.cancel. Returns the child's exit status, -2 on
 * timeout, -1 on other errors. `child_pid` (optional) receives the child
 * pid the moment it is forked, so a cancel racing the fork can miss at
 * worst a not-yet-existent process, never kill the wrong one. */
static int run_timed(const char *cmd, char *out, size_t len,
		     int timeout_sec, volatile pid_t *child_pid)
{
	int pfd[2];
	if (pipe(pfd) < 0)
		return -1;
	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (child_pid)
		*child_pid = pid;
	if (pid == 0) {
		setsid();
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	size_t got = 0;
	if (out && len)
		out[0] = '\0';
	time_t deadline = time(NULL) + timeout_sec;

	for (;;) {
		fd_set rf;
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
		FD_ZERO(&rf);
		FD_SET(pfd[0], &rf);
		int r = select(pfd[0] + 1, &rf, NULL, NULL, &tv);
		if (r > 0) {
			char buf[1024];
			ssize_t n = read(pfd[0], buf, sizeof(buf));
			if (n <= 0)
				break;	/* EOF: child tree exited */
			if (out && got + 1 < len) {
				size_t cpy = (size_t)n < len - 1 - got
					     ? (size_t)n : len - 1 - got;
				memcpy(out + got, buf, cpy);
				got += cpy;
				out[got] = '\0';
			}
		} else if (r == 0) {
			if (time(NULL) >= deadline) {
				kill(-pid, SIGKILL);
				int st;
				while (waitpid(pid, &st, 0) != pid)
					;
				close(pfd[0]);
				return -2;
			}
		} else {
			break;
		}
	}
	close(pfd[0]);
	int status = 0;
	if (waitpid(pid, &status, 0) != pid) {
		fprintf(stderr, "otad: waitpid %d: %s\n", pid, strerror(errno));
		return -1;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return -100 - WTERMSIG(status);   /* the caller names the signal */
	return -1;
}

/* A failed (or killed) install leaves swu_mode/swu_param/swu_software
 * set in the U-Boot env — S99swupdate_autorun would re-enter the failing
 * loop at every boot. Empty them (the autorun script treats empty
 * swu_mode as "nothing to do"). */
static void clean_swu_env(void)
{
	env_set("swu_mode", "");
	env_set("swu_param", "");
	env_set("swu_software", "");
}

/* ── ubus methods ────────────────────────────────────────────── */

static int otad_status(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	char val[64];
	int slot = active_slot();

	blob_buf_init(&b, 0);

	pthread_mutex_lock(&install_lock);
	blobmsg_add_string(&b, "state", install_state_str());
	blobmsg_add_u32(&b, "install_id", install_id);
	pthread_mutex_unlock(&install_lock);
	blobmsg_add_string(&b, "slot", slot == 'A' ? "A" : "B");
	blobmsg_add_string(&b, "inactive_slot", slot == 'A' ? "B" : "A");
	pthread_mutex_lock(&install_lock);
	blobmsg_add_u32(&b, "pct", install_pct);
	pthread_mutex_unlock(&install_lock);

	if (env_get("bootcount", val, sizeof(val)) == 0)
		blobmsg_add_u32(&b, "bootcount", atoi(val));
	else
		blobmsg_add_u32(&b, "bootcount", 0);
	blobmsg_add_u8(&b, "boot_confirmed", boot_confirmed ? 1 : 0);

	if (install_sha[0])
		blobmsg_add_string(&b, "sha256", install_sha);
	if (install_error[0])
		blobmsg_add_string(&b, "last_error", install_error);

	ubus_send_reply(c, req, b.head);
	return 0;
}

static int otad_rollback(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	int cur = active_slot();
	/* Flip to the other slot (unconditional env scripts — the U-Boot has
	 * no Hush parser) and leave altbootcmd pointing back at the slot we
	 * are leaving, so a failing target rolls back here. */
	if (cur == 'A') {
		env_set("boot_partition", "bootB");
		env_set("root_partition", "rootfsB");
		env_set("mmc_root", "/dev/by-name/rootfsB");
		env_set("riscv_partition", "riscv0-r");
		set_altbootcmd('B');
	} else {
		env_set("boot_partition", "bootA");
		env_set("root_partition", "rootfsA");
		env_set("mmc_root", "/dev/by-name/rootfsA");
		env_set("riscv_partition", "riscv0");
		set_altbootcmd('A');
	}
	staged_reboot = 1;
	env_set("bootcount", "0");

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "action", "switching_slot_and_rebooting");
	ubus_send_reply(c, req, b.head);
	sync();
	sleep(1);
	reboot(RB_AUTOBOOT);
	return 0;
}

/* Staged uploads: POST /v1/ota/upload spools regoggles-upload-*.swu into
 * /mnt/UDISK and nothing removed them (11 × 32 MB in one night on the
 * bench). Rule: the newest STAGE_KEEP survive a prune, an image is removed
 * as soon as it is installed (board or WQ). Only our own upload naming is
 * touched — an image someone put there by hand stays. A cancelled or
 * failed install keeps its image: the retry needs it. */
#define STAGE_KEEP 2
static const char *const stage_dirs[] = { "/mnt/UDISK", "/tmp", NULL };

static int stage_ours(const char *name)
{
	size_t n = strlen(name);
	return !strncmp(name, "regoggles-upload-", 17) && n > 21 &&
	       !strcmp(name + n - 4, ".swu");
}

/* path is one of ours and not in use by a running install -> unlink it */
static void stage_remove(const char *path)
{
	const char *slash = strrchr(path, '/');
	if (!slash || !stage_ours(slash + 1))
		return;
	for (int d = 0; stage_dirs[d]; d++) {
		size_t l = strlen(stage_dirs[d]);
		if (!strncmp(path, stage_dirs[d], l) && path[l] == '/') {
			pthread_mutex_lock(&install_lock);
			int busy = install_running && !strcmp(install_path, path);
			pthread_mutex_unlock(&install_lock);
			pthread_mutex_lock(&wq_lock);
			busy |= wq_running && !strcmp(wq_path, path);
			pthread_mutex_unlock(&wq_lock);
			pthread_mutex_lock(&samd21_lock);
			busy |= samd21_running && !strcmp(samd21_path, path);
			pthread_mutex_unlock(&samd21_lock);
			busy |= mod_is_busy_with(NULL, path);
			if (!busy)
				unlink(path);
			return;
		}
	}
}

/* keep the newest STAGE_KEEP staged images, delete the rest */
static void stage_prune(void)
{
	struct { char path[600]; time_t mtime; } files[32];
	int n = 0;
	for (int d = 0; stage_dirs[d]; d++) {
		DIR *dir = opendir(stage_dirs[d]);
		if (!dir)
			continue;
		struct dirent *ent;
		while ((ent = readdir(dir)) && n < 32) {
			if (!stage_ours(ent->d_name))
				continue;
			char path[600];
			struct stat st;
			snprintf(path, sizeof(path), "%s/%s", stage_dirs[d],
				 ent->d_name);
			if (stat(path, &st) < 0 || !S_ISREG(st.st_mode))
				continue;
			/* newest first */
			int i = n;
			while (i > 0 && files[i - 1].mtime < st.st_mtime) {
				files[i] = files[i - 1];
				i--;
			}
			snprintf(files[i].path, sizeof(files[i].path), "%s", path);
			files[i].mtime = st.st_mtime;
			n++;
		}
		closedir(dir);
	}
	for (int i = STAGE_KEEP; i < n; i++)
		stage_remove(files[i].path);
}

static int otad_list(struct ubus_context *c, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "images");

	stage_prune();   /* the list stays bounded without a reboot too */
	const char *dirs[] = { "/tmp", "/mnt/UDISK", NULL };
	for (int d = 0; dirs[d]; d++) {
		DIR *dir = opendir(dirs[d]);
		if (!dir) continue;
		struct dirent *ent;
		while ((ent = readdir(dir))) {
			char path[512];
			snprintf(path, sizeof(path), "%s/%s", dirs[d],
				 ent->d_name);
			struct stat st;
			if (stat(path, &st) < 0 || !S_ISREG(st.st_mode))
				continue;
			if (!strstr(ent->d_name, ".swu"))
				continue;
			void *t = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "file", path);
			blobmsg_add_u64(&b, "size",
					(unsigned long long)st.st_size);
			blobmsg_close_table(&b, t);
		}
		closedir(dir);
	}

	blobmsg_close_array(&b, arr);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* State string shared by ota.status and the ota.progress timer.
 * Caller holds install_lock. */
static const char *install_state_str(void)
{
	if (install_running)
		return "installing";
	if (install_exit_code == 0)
		return "done";
	if (install_exit_code > 0)
		return "failed";
	return "idle";
}

/* Install worker: everything slow lives here (run_timed caps SWUpdate at
 * 15 min). Updates shared state under install_lock; never touches ubus. */
static void *install_worker(void *arg)
{
	(void)arg;
	char cmd[1024], sw_out[4096] = "";
	int cur, rc, next;

	cur = active_slot();
	next = cur == 'A' ? 'B' : 'A';
	/* belt and braces: never let swupdate write the slot this kernel
	 * runs from, even if some other path computed the slots */
	if (next == running_slot()) {
		pthread_mutex_lock(&install_lock);
		install_running = 0;
		install_exit_code = 1;
		snprintf(install_error, sizeof(install_error),
			 "refused: target slot %c is the running rootfs", next);
		pthread_mutex_unlock(&install_lock);
		return NULL;
	}
	env_apply_cfg();   /* base layer via the safe CLI right before spawn */
	set_slot_vars(cur); /* …pointing at the RUNNING slot: a power loss during
			     * the install must reboot into the slot that works */
	char path[512];
	pthread_mutex_lock(&install_lock);
	snprintf(path, sizeof(path), "%s", install_path);
	pthread_mutex_unlock(&install_lock);
	snprintf(cmd, sizeof(cmd),
		 "/sbin/swupdate -v -i %s -e stable,now_%c_next_%c 2>&1",
		 path, cur, next);

	pthread_mutex_lock(&install_lock);
	install_pct = 10;
	int cancelled_early = install_cancel_req;
	pthread_mutex_unlock(&install_lock);

	if (cancelled_early) {
		pthread_mutex_lock(&install_lock);
		install_running = 0;
		install_exit_code = 125;
		install_pct = 0;
		snprintf(install_error, sizeof(install_error),
			 "cancelled by request");
		pthread_mutex_unlock(&install_lock);
		return NULL;
	}

	/* Blocking run with a hard timeout: swupdate_cmd.sh loops forever
	 * on a failing install; without the cap a corrupt payload would
	 * wedge the worker forever. run_timed publishes the child pid
	 * DIRECTLY into install_child (the worker is blocked inside the
	 * call, so it cannot copy it itself); ota.cancel kills by process
	 * group, taking the whole retry tree. */
	rc = run_timed(cmd, sw_out, sizeof(sw_out), 900, &install_child);
	pthread_mutex_lock(&install_lock);
	install_child = -1;
	pthread_mutex_unlock(&install_lock);

	/* Finalize state BEFORE clearing install_running: observers (ota.status,
	 * ota.progress) must never see state=failed with a stale error string.
	 * clean_swu_env (several fw_setenv forks — slow on the V881) runs AFTER
	 * the state is final, outside the lock. */
	const char *msg = NULL;
	char msgbuf[512];
	if (rc == 0) {
		install_pct = 100;
		staged_reboot = 1;
		/* cold-env immunity: if swupdate's env write wiped the flip,
		 * re-apply base + flip so the next boot lands on the new slot */
		if (env_verify_or_repair(cur == 'A' ? 'B' : 'A'))
			snprintf(install_error + strlen(install_error),
				 sizeof(install_error) - strlen(install_error),
				 "note: env repaired after install");
	} else if (rc == -2) {
		msg = "swupdate timed out (15 min), install tree killed";
	} else if (rc < 0 && install_cancel_req) {
		msg = "cancelled by request";
	} else if (rc <= -100) {
		snprintf(msgbuf, sizeof(msgbuf), "swupdate killed by signal %d: %.200s",
			 -100 - rc, sw_out);
		msg = msgbuf;
	} else if (rc < 0) {
		snprintf(msgbuf, sizeof(msgbuf),
			 "swupdate killed or internal error (rc=%d): %.200s",
			 rc, sw_out);
		msg = msgbuf;
	} else {
		snprintf(msgbuf, sizeof(msgbuf),
			 "swupdate failed (exit=%d): %.200s", rc, sw_out);
		msg = msgbuf;
	}

	pthread_mutex_lock(&install_lock);
	/* Map run_timed's negative codes onto positive exit codes: -1 must
	 * not leak into install_exit_code, where -1 is the "never ran" (idle)
	 * sentinel — a killed/timed-out install is FAILED, not idle. */
	if (rc == -2)
		install_exit_code = 124;	/* timeout convention */
	else if (rc < 0)
		install_exit_code = 125;	/* child killed / internal */
	else
		install_exit_code = rc;
	if (rc != 0)
		install_pct = 0;
	if (msg)
		snprintf(install_error, sizeof(install_error), "%s", msg);
	install_running = 0;
	pthread_mutex_unlock(&install_lock);

	if (rc != 0) {
		/* Keep the board on the current slot: empty the swu_* env so
		 * S99swupdate_autorun does not re-enter the failing install
		 * at the next boot. A cancelled/failed swupdate may ALSO have
		 * wiped the env mid-write (board-verified: a cancel 1 s in
		 * left boot_partition undefined) — verify the env still names
		 * the CURRENT slot and repair if the cold-env bug fired. */
		clean_swu_env();
		env_verify_or_repair(cur);
	} else {
		stage_remove(path);   /* installed: the staged copy is spent */
	}
	return NULL;
}

/* ota.progress timer (1 s, main loop): emit on state/pct change only. */
static struct uloop_timeout progress_timer;
static void progress_tick(struct uloop_timeout *t)
{
	(void)t;
	unsigned int id;
	int pct;
	const char *state;
	char wstate[16];
	char sstate[16];

	pthread_mutex_lock(&install_lock);
	id = install_id;
	pct = install_pct;
	state = install_state_str();
	pthread_mutex_unlock(&install_lock);

	if (!(id == ev_id && strcmp(state, ev_state) == 0 && pct == ev_pct)) {
		blob_buf_init(&b, 0);
		blobmsg_add_string(&b, "target", "board");
		blobmsg_add_u32(&b, "install_id", id);
		blobmsg_add_string(&b, "state", state);
		blobmsg_add_u32(&b, "pct", pct);
		ubus_send_event(ctx, "ota.progress", b.head);
		ev_id = id;
		snprintf(ev_state, sizeof(ev_state), "%s", state);
		ev_pct = pct;
	}

	pthread_mutex_lock(&wq_lock);
	id = wq_id;
	pct = wq_pct;
	snprintf(wstate, sizeof(wstate), "%s", wq_state_str());
	pthread_mutex_unlock(&wq_lock);
	if (!(id == wq_ev_id && strcmp(wstate, wq_ev_state) == 0 && pct == wq_ev_pct)) {
		blob_buf_init(&b, 0);
		blobmsg_add_string(&b, "target", "wq");
		blobmsg_add_u32(&b, "install_id", id);
		blobmsg_add_string(&b, "state", wstate);
		blobmsg_add_u32(&b, "pct", pct);
		ubus_send_event(ctx, "ota.progress", b.head);
		wq_ev_id = id;
		snprintf(wq_ev_state, sizeof(wq_ev_state), "%s", wstate);
		wq_ev_pct = pct;
	}

	pthread_mutex_lock(&samd21_lock);
	id = samd21_id;
	pct = samd21_pct;
	snprintf(sstate, sizeof(sstate), "%s", samd21_state_str());
	pthread_mutex_unlock(&samd21_lock);
	if (!(id == samd21_ev_id && strcmp(sstate, samd21_ev_state) == 0 &&
	      pct == samd21_ev_pct)) {
		blob_buf_init(&b, 0);
		blobmsg_add_string(&b, "target", "samd21");
		blobmsg_add_u32(&b, "install_id", id);
		blobmsg_add_string(&b, "state", sstate);
		blobmsg_add_u32(&b, "pct", pct);
		ubus_send_event(ctx, "ota.progress", b.head);
		samd21_ev_id = id;
		snprintf(samd21_ev_state, sizeof(samd21_ev_state), "%s", sstate);
		samd21_ev_pct = pct;
	}

	mod_progress_tick(ctx, &b);

	uloop_timeout_set(&progress_timer, 1000);
}

/* Install via SWUpdate. otad is a supervisor — SWUpdate does the
 * actual partition writing, verification, and env switching. */
static int otad_install(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
	struct blob_attr *msg)
{
	struct blob_attr *tb[__INSTALL_MAX];
	blobmsg_parse(install_policy, __INSTALL_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[INSTALL_PATH])
		return UBUS_STATUS_INVALID_ARGUMENT;

	const char *path = blobmsg_get_string(tb[INSTALL_PATH]);

	/* Validate: .swu file exists */
	struct stat st;
	if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
		snprintf(install_error, sizeof(install_error),
			 "file not found: %s", path);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (!strstr(path, ".swu")) {
		snprintf(install_error, sizeof(install_error),
			 "not a .swu package: %s", path);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	if (tb[INSTALL_TARGET] &&
	    strcmp(blobmsg_get_string(tb[INSTALL_TARGET]), "slot") != 0) {
		snprintf(install_error, sizeof(install_error),
			 "unsupported target (bundle has slot selections only)");
		return UBUS_STATUS_NOT_SUPPORTED;
	}

	/* Cold-env guard (2026-11-16 note): after a fresh full flash the
	 * first in-swupdate env write rebuilds env from compiled defaults
	 * and hangs U-Boot. Refuse to install until the switch scripts are
	 * provably present — the restore is scripts/ota-env-restore.sh. */
	char probe[256];
	if (env_get("switch_to_A", probe, sizeof(probe)) != 0) {
		snprintf(install_error, sizeof(install_error),
			 "cold env: switch_to_A missing — run ota-env-restore "
			 "before the first OTA after a flash");
		return UBUS_STATUS_NOT_SUPPORTED;
	}

	/* Reserve the single install slot BEFORE the slow steps (sha256 of a
	 * full image takes seconds on the V881): a concurrent install.local
	 * must see the slot taken, not sneak past the check mid-sha. One
	 * install at a time across ALL targets (board, WQ, the MCU modules). */
	pthread_mutex_lock(&wq_lock);
	int wq_busy = wq_running || wq_resetting;
	pthread_mutex_unlock(&wq_lock);
	pthread_mutex_lock(&samd21_lock);
	int s21_busy = samd21_running;
	pthread_mutex_unlock(&samd21_lock);
	pthread_mutex_lock(&install_lock);
	if (install_running || wq_busy || s21_busy || mod_busy_global()) {
		pthread_mutex_unlock(&install_lock);
		snprintf(install_error, sizeof(install_error),
			 "install already in progress");
		return UBUS_STATUS_NO_DATA;         /* E_STATE */
	}
	install_running = 1;
	install_id++;
	install_exit_code = -1;
	install_error[0] = '\0';
	install_pct = 0;
	install_cancel_req = 0;
	install_child = -1;
	snprintf(install_path, sizeof(install_path), "%s", path);
	pthread_mutex_unlock(&install_lock);

	/* Get source SHA256 for audit (the one deliberately sync step left:
	 * seconds for a full image, versus the 15-minute install it audits) */
	char sha_cmd[600];
	char sha[65] = "";
	snprintf(sha_cmd, sizeof(sha_cmd),
		 "sha256sum %s 2>/dev/null | cut -c1-64", path);
	run_cmd(sha_cmd, sha, sizeof(sha));
	pthread_mutex_lock(&install_lock);
	snprintf(install_sha, sizeof(install_sha), "%s", sha);
	pthread_mutex_unlock(&install_lock);

	int cur = active_slot();

	/* Check swupdate exists first (graceful degradation). */
	if (access("/sbin/swupdate", X_OK) != 0) {
		pthread_mutex_lock(&install_lock);
		install_running = 0;
		install_exit_code = 1;
		snprintf(install_error, sizeof(install_error),
			 "swupdate not found — SWUpdate package not installed");
		pthread_mutex_unlock(&install_lock);
	} else {
		/* Fire-and-forget: the worker owns everything slow; this
		 * method returns immediately so the caller (and otad's
		 * uloop) never wait out the install. A cancel that raced
		 * the spawn is honored without starting swupdate. */
		if (install_cancel_req) {
			pthread_mutex_lock(&install_lock);
			install_running = 0;
			install_exit_code = 125;
			snprintf(install_error, sizeof(install_error),
				 "cancelled by request");
			pthread_mutex_unlock(&install_lock);
		} else {
			pthread_t tid;
			if (pthread_create(&tid, NULL, install_worker, NULL) != 0) {
				pthread_mutex_lock(&install_lock);
				install_running = 0;
				install_exit_code = 1;
				snprintf(install_error, sizeof(install_error),
					 "pthread_create failed");
				pthread_mutex_unlock(&install_lock);
			}
			pthread_detach(tid);
		}
	}

	/* Reply with install info (state is already visible via ota.status
	 * and ota.progress events carry the live transitions) */
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "install_id", install_id);
	blobmsg_add_string(&b, "sha256", install_sha);
	blobmsg_add_u64(&b, "size", (unsigned long long)st.st_size);
	blobmsg_add_string(&b, "target_slot", cur == 'A' ? "B" : "A");
	blobmsg_add_string(&b, "method", "swupdate");
	ubus_send_reply(c, req, b.head);

	return 0;
}

/* Cancel the running install: SIGKILL the swupdate process GROUP (the
 * retry tree), leaving the current slot untouched; the worker maps this
 * to state=failed / "cancelled by request". */
enum { CANCEL_ID, __CANCEL_MAX };
static const struct blobmsg_policy cancel_policy[] = {
	[CANCEL_ID] = { .name = "install_id", .type = BLOBMSG_TYPE_INT32 },
};

static int otad_cancel(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__CANCEL_MAX];
	blobmsg_parse(cancel_policy, __CANCEL_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[CANCEL_ID])
		return UBUS_STATUS_INVALID_ARGUMENT;
	uint32_t id = blobmsg_get_u32(tb[CANCEL_ID]);

	/* the samd21 install aborts its bootloader session between chunks
	 * (worker-side) */
	pthread_mutex_lock(&samd21_lock);
	if (samd21_running && id == samd21_id) {
		samd21_cancel_req = 1;
		pthread_mutex_unlock(&samd21_lock);
		blob_buf_init(&b, 0);
		blobmsg_add_u32(&b, "cancelled", 1);
		blobmsg_add_u32(&b, "install_id", id);
		blobmsg_add_string(&b, "target", "samd21");
		ubus_send_reply(c, req, b.head);
		return 0;
	}
	pthread_mutex_unlock(&samd21_lock);

	/* a module install aborts between pages / rows (worker-side) */
	for (int i = 0; i < MOD_TARGETS_COUNT; i++) {
		struct mod_ota *m = mod_targets[i];

		if (mod_cancel_one(m, id)) {
			blob_buf_init(&b, 0);
			blobmsg_add_u32(&b, "cancelled", 1);
			blobmsg_add_u32(&b, "install_id", id);
			blobmsg_add_string(&b, "target", m->name);
			ubus_send_reply(c, req, b.head);
			return 0;
		}
	}

	/* the WQ install aborts its session between batches (worker-side) */
	pthread_mutex_lock(&wq_lock);
	if (wq_running && id == wq_id) {
		wq_cancel_req = 1;
		pthread_mutex_unlock(&wq_lock);
		blob_buf_init(&b, 0);
		blobmsg_add_u32(&b, "cancelled", 1);
		blobmsg_add_u32(&b, "install_id", id);
		blobmsg_add_string(&b, "target", "wq");
		ubus_send_reply(c, req, b.head);
		return 0;
	}
	pthread_mutex_unlock(&wq_lock);

	pthread_mutex_lock(&install_lock);
	if (!install_running) {
		pthread_mutex_unlock(&install_lock);
		snprintf(install_error, sizeof(install_error),
			 "no install in progress");
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (id != install_id) {
		pthread_mutex_unlock(&install_lock);
		return UBUS_STATUS_NOT_FOUND;
	}
	install_cancel_req = 1;
	pid_t child = (pid_t)install_child;
	pthread_mutex_unlock(&install_lock);

	int killed = 0;
	if (child > 0)
		killed = kill(-child, SIGKILL) == 0;

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "cancelled", 1);
	blobmsg_add_u32(&b, "install_id", id);
	blobmsg_add_u32(&b, "signalled", killed);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* ── WQ firmware OTA (regoggles.ota, target "wq") ─────────────── */

static void wq_progress_cb(void *arg, int pct, const char *stage)
{
	(void)arg;
	pthread_mutex_lock(&wq_lock);
	wq_pct = pct > 100 ? 100 : pct;
	snprintf(wq_stage, sizeof(wq_stage), "%s", stage);
	pthread_mutex_unlock(&wq_lock);
}

/* Runs the upload; never touches ubus (the timer emits the events). */
static void *wq_worker(void *arg)
{
	(void)arg;
	char err[256] = "";
	char path[512];
	int rc, acked;

	pthread_mutex_lock(&wq_lock);
	snprintf(path, sizeof(path), "%s", wq_path);
	pthread_mutex_unlock(&wq_lock);

	rc = wq_ota_install(path, wq_progress_cb, NULL, &wq_cancel_req, err,
			    sizeof(err));

	if (rc == 0)
		wq_mark("done", "");
	else if (rc == 1)
		wq_mark("done", "already committed");
	else
		wq_mark("failed", err);

	pthread_mutex_lock(&wq_lock);
	wq_running = 0;
	wq_exit = rc == 0 ? 0 : rc == 1 ? 1 : 2;
	snprintf(wq_error, sizeof(wq_error), "%s", rc < 0 ? err : "");
	if (rc == 0)
		snprintf(wq_stage, sizeof(wq_stage), "committed");
	if (rc == 1)
		snprintf(wq_stage, sizeof(wq_stage), "already committed");
	wq_resetting = (rc == 0 || rc == 1);
	pthread_mutex_unlock(&wq_lock);
	if (rc == 0 || rc == 1) {
		/* the progress tick reports the final state before the WQ
		 * takes the board down */
		sleep(1);
		stage_remove(path);   /* committed: the staged copy is spent */
		sync();
		acked = wq_ota_reset();      /* blocks until the WQ answers */
		pthread_mutex_lock(&wq_lock);
		if (acked == 0) {
			snprintf(wq_stage, sizeof(wq_stage), "%s - WQ rebooting",
				 rc == 0 ? "committed" : "already committed");
		} else {
			snprintf(wq_stage, sizeof(wq_stage), "committed - WQ reset not acknowledged");
			snprintf(wq_error, sizeof(wq_error), "WQ did not acknowledge the reset");
		}
		wq_resetting = 0;
		pthread_mutex_unlock(&wq_lock);
	}
	fprintf(stderr, "otad: wq install #%u -> %s%s\n", wq_id,
		rc == 0 ? "committed" : rc == 1 ? "already committed" : "failed",
		rc < 0 ? err : "");
	return NULL;
}

/* ── firmware the image ships for the companion ───────────────
 * /etc/regoggles/bundled-firmware (setup.sh, from firmware-bundle/): one
 * line per target — "<target> <version> <path> <sha256>". The companion's
 * line is read once at start; a chip on another version is offered the
 * bundled file through ota.wq.status. Another version, not only an older
 * one: going back is one click too. */
#define BUNDLED_MANIFEST "/etc/regoggles/bundled-firmware"

struct bundled_fw {
	char target[12], version[32], path[128], sha[72];
	int ok;                  /* the file is there and is what the manifest says */
};

static struct bundled_fw bundled[6];
static int n_bundled;

static const struct bundled_fw *bundled_get(const char *target)
{
	for (int i = 0; i < n_bundled; i++)
		if (!strcmp(bundled[i].target, target))
			return &bundled[i];
	return NULL;
}

static void bundled_load(void)
{
	FILE *f = fopen(BUNDLED_MANIFEST, "r");
	char line[320], cmd[192], got[80] = "";

	if (!f)
		return;
	while (n_bundled < (int)(sizeof(bundled) / sizeof(bundled[0])) &&
	       fgets(line, sizeof(line), f)) {
		char tgt[12], ver[32], path[128], sha[72];
		struct bundled_fw *bf = &bundled[n_bundled];

		if (sscanf(line, "%11s %31s %127s %71s", tgt, ver, path, sha) != 4)
			continue;
		snprintf(bf->target, sizeof(bf->target), "%s", tgt);
		snprintf(bf->version, sizeof(bf->version), "%s", ver);
		snprintf(bf->path, sizeof(bf->path), "/%s", path);   /* absolute: what the install calls take */
		snprintf(bf->sha, sizeof(bf->sha), "%s", sha);
		n_bundled++;
	}
	fclose(f);
	for (int i = 0; i < n_bundled; i++) {
		struct bundled_fw *bf = &bundled[i];

		snprintf(cmd, sizeof(cmd), "sha256sum %s 2>/dev/null", bf->path);
		f = popen(cmd, "r");
		if (!f)
			continue;
		if (fgets(got, sizeof(got), f) && !strncmp(got, bf->sha, strlen(bf->sha)))
			bf->ok = 1;
		pclose(f);
	}
}

static int otad_wq_status(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct wq_ota_info q;
	int link = -1;

	pthread_mutex_lock(&wq_lock);
	int busy = wq_running;
	pthread_mutex_unlock(&wq_lock);
	blob_buf_init(&b, 0);
	int present = wq_ota_present();
	blobmsg_add_u8(&b, "present", present);
	char fw[64];

	wq_ota_fw_version(fw, sizeof(fw));
	if (fw[0])
		blobmsg_add_string(&b, "fw", fw);
	const struct bundled_fw *bw = bundled_get("wq");
	if (bw && bw->version[0]) {
		void *bt = blobmsg_open_table(&b, "bundled");

		blobmsg_add_string(&b, "version", bw->version);
		blobmsg_add_string(&b, "path", bw->path);
		blobmsg_add_u8(&b, "ok", bw->ok);
		blobmsg_close_table(&b, bt);
		/* the companion runs another version than the image ships */
		blobmsg_add_u8(&b, "update_available",
			       bw->ok && fw[0] && strcmp(fw, bw->version) != 0);
	}
	if (present && busy) {
		/* the worker owns /dev/wq_ota: a query now would interleave
		 * with its fragment window */
		blobmsg_add_string(&b, "link", "busy");
	} else if (present) {
		link = wq_ota_query(&q);
		blobmsg_add_string(&b, "link", link == 0 ? "ok" : "dead");
		if (link == 0) {
			blobmsg_add_u32(&b, "result", q.result);
			blobmsg_add_u32(&b, "state", q.state);
			blobmsg_add_u32(&b, "transfer_id", q.transfer_id);
			blobmsg_add_u32(&b, "durable_offset", q.durable_offset);
			blobmsg_add_u32(&b, "space_size", q.space_size);
			blobmsg_add_u32(&b, "image_crc32", q.image_crc32);
			blobmsg_add_u32(&b, "max_fragment_len", q.max_fragment_len);
			blobmsg_add_u32(&b, "max_pages_per_batch", q.max_pages_per_batch);
			blobmsg_add_u32(&b, "secure_ota", q.secure_ota);
		}
	}
	pthread_mutex_lock(&wq_lock);
	void *t = blobmsg_open_table(&b, "install");
	blobmsg_add_string(&b, "state", wq_state_str());
	blobmsg_add_u32(&b, "install_id", wq_id);
	blobmsg_add_u32(&b, "pct", wq_pct);
	if (wq_stage[0])
		blobmsg_add_string(&b, "stage", wq_stage);
	if (wq_error[0])
		blobmsg_add_string(&b, "error", wq_error);
	blobmsg_close_table(&b, t);
	pthread_mutex_unlock(&wq_lock);
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { WQI_PATH, __WQI_MAX };
static const struct blobmsg_policy wq_install_policy[] = {
	[WQI_PATH] = { .name = "path", .type = BLOBMSG_TYPE_STRING },
};

/* ota.wq.install {path}: path = an uploaded inner FOTA image
 * (magic 0xABCD6543). Returns at once; progress on ota.progress
 * (target "wq"). After COMMIT otad asks the WQ to reset: the WQ switches
 * to the new image and the board power-cycles with it. */
static int otad_wq_install(struct ubus_context *c, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct blob_attr *tb[__WQI_MAX];
	blobmsg_parse(wq_install_policy, __WQI_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[WQI_PATH])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *path = blobmsg_get_string(tb[WQI_PATH]);
	struct stat st;
	if (!path || path[0] != '/' || strstr(path, "..") ||
	    stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4) {
		snprintf(wq_error, sizeof(wq_error), "path must be a staged fota image");
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (!wq_ota_present()) {
		snprintf(wq_error, sizeof(wq_error),
			 "no /dev/wq_ota (WQ driver without OTA passthrough)");
		return UBUS_STATUS_NOT_SUPPORTED;
	}
	pthread_mutex_lock(&install_lock);
	int busy = install_running;
	pthread_mutex_unlock(&install_lock);
	pthread_mutex_lock(&samd21_lock);
	int s21_busy = samd21_running;
	pthread_mutex_unlock(&samd21_lock);
	pthread_mutex_lock(&wq_lock);      /* one install at a time, any target */
	if (busy || s21_busy || wq_running || wq_resetting || mod_busy_global()) {
		pthread_mutex_unlock(&wq_lock);
		snprintf(wq_error, sizeof(wq_error), "install already in progress");
		return UBUS_STATUS_NO_DATA;         /* E_STATE */
	}
	wq_running = 1;
	wq_id++;
	wq_exit = -1;
	wq_pct = 0;
	wq_error[0] = '\0';
	snprintf(wq_stage, sizeof(wq_stage), "starting");
	snprintf(wq_path, sizeof(wq_path), "%s", path);
	wq_cancel_req = 0;
	pthread_mutex_unlock(&wq_lock);

	pthread_t tid;
	if (pthread_create(&tid, NULL, wq_worker, NULL) != 0) {
		pthread_mutex_lock(&wq_lock);
		wq_running = 0;
		wq_exit = 2;
		snprintf(wq_error, sizeof(wq_error), "pthread_create failed");
		pthread_mutex_unlock(&wq_lock);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	pthread_detach(tid);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	blobmsg_add_string(&b, "target", "wq");
	blobmsg_add_u32(&b, "install_id", wq_id);
	blobmsg_add_u64(&b, "size", (unsigned long long)st.st_size);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* ── SAMD21 module OTA (regoggles.ota, target "samd21") ───────── */

static void samd21_progress_cb(void *arg, int pct, const char *stage)
{
	(void)arg;
	pthread_mutex_lock(&samd21_lock);
	samd21_pct = pct > 100 ? 100 : pct;
	snprintf(samd21_stage, sizeof(samd21_stage), "%s", stage);
	pthread_mutex_unlock(&samd21_lock);
}

/* Runs the install; never touches ubus (the timer emits the events). */
static void *samd21_worker(void *arg)
{
	(void)arg;
	char err[256] = "";
	char path[512];
	int rc;

	pthread_mutex_lock(&samd21_lock);
	snprintf(path, sizeof(path), "%s", samd21_path);
	pthread_mutex_unlock(&samd21_lock);

	rc = samd21_ota_install(path, samd21_progress_cb, NULL,
				&samd21_cancel_req, err, sizeof(err));

	pthread_mutex_lock(&samd21_lock);
	samd21_running = 0;
	samd21_exit = rc == 0 ? 0 : 2;
	snprintf(samd21_error, sizeof(samd21_error), "%s", rc != 0 ? err : "");
	if (rc == 0) {
		samd21_pct = 100;
		snprintf(samd21_stage, sizeof(samd21_stage), "done");
	}
	pthread_mutex_unlock(&samd21_lock);
	if (rc == 0)
		stage_remove(path);   /* installed: the staged copy is spent */
	fprintf(stderr, "otad: samd21 install #%u -> %s%s\n", samd21_id,
		rc == 0 ? "done" : "failed", rc != 0 ? err : "");
	return NULL;
}

static int otad_samd21_status(struct ubus_context *c, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	struct samd21_ota_info q;

	pthread_mutex_lock(&samd21_lock);
	int busy = samd21_running;
	pthread_mutex_unlock(&samd21_lock);
	blob_buf_init(&b, 0);
	int present = samd21_ota_present();
	blobmsg_add_u8(&b, "present", present);
	char fw[64];

	samd21_ota_fw_version(fw, sizeof(fw));
	if (fw[0])
		blobmsg_add_string(&b, "fw", fw);
	int linked = 0;      /* the module answered the query */

	if (present && busy) {
		/* the worker owns the bus: a query now would interleave with
		 * its chunk stream */
		blobmsg_add_string(&b, "link", "busy");
	} else if (present) {
		int link = samd21_ota_query(&q);
		blobmsg_add_string(&b, "link", link == 0 ? "ok" : "dead");
		if (link == 0) {
			linked = 1;
			blobmsg_add_u32(&b, "version", q.version);
			blobmsg_add_u32(&b, "build_id", q.build_id);
			blobmsg_add_u32(&b, "fw_state", q.fw_state);
			blobmsg_add_u32(&b, "boot_count", q.boot_count);
			blobmsg_add_u32(&b, "in_boot", !!(q.fw_state & 0x08));
			blobmsg_add_string(&b, "active_slot",
					   (q.fw_state & 0x04) ? "B" : "A");
			blobmsg_add_u32(&b, "slot_a_ok", !!(q.fw_state & 0x01));
			blobmsg_add_u32(&b, "slot_b_ok", !!(q.fw_state & 0x02));
		}
	}
	/* the image ships the module's firmware package (both slot images):
	 * an install takes the inactive slot's image from it. The version is
	 * the build id; another build is one install away */
	{
		const struct bundled_fw *bs = bundled_get("samd21");

		if (bs && bs->version[0]) {
			void *bt = blobmsg_open_table(&b, "bundled");

			blobmsg_add_string(&b, "version", bs->version);
			blobmsg_add_string(&b, "path", bs->path);
			blobmsg_add_u8(&b, "ok", bs->ok);
			blobmsg_close_table(&b, bt);
			blobmsg_add_u8(&b, "update_available",
				       bs->ok && linked &&
				       q.build_id != (uint32_t)strtoul(bs->version, NULL, 16));
		}
	}
	pthread_mutex_lock(&samd21_lock);
	void *t = blobmsg_open_table(&b, "install");
	blobmsg_add_string(&b, "state", samd21_state_str());
	blobmsg_add_u32(&b, "install_id", samd21_id);
	blobmsg_add_u32(&b, "pct", samd21_pct);
	if (samd21_stage[0])
		blobmsg_add_string(&b, "stage", samd21_stage);
	if (samd21_error[0])
		blobmsg_add_string(&b, "error", samd21_error);
	blobmsg_close_table(&b, t);
	pthread_mutex_unlock(&samd21_lock);
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { S21I_PATH, __S21I_MAX };
static const struct blobmsg_policy samd21_install_policy[] = {
	[S21I_PATH] = { .name = "path", .type = BLOBMSG_TYPE_STRING },
};

/* ota.samd21.install {path}: path = the module's firmware package built
 * by mcu/samd21-bridge (tools/mkfw.py, both slot images). The installer
 * targets the INACTIVE slot, takes that slot's image from the package,
 * validates its reset vector and runs the bootloader OTA session
 * (BEGIN -> stream -> FINALIZE -> ACTIVATE), proves the handover with a
 * bootloader new enough for it and rebinds the
 * bridge driver once the new image is up. Returns at once; progress on
 * ota.progress (target "samd21"). */
static int otad_samd21_install(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req, const char *method,
			       struct blob_attr *msg)
{
	struct blob_attr *tb[__S21I_MAX];
	blobmsg_parse(samd21_install_policy, __S21I_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[S21I_PATH])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *path = blobmsg_get_string(tb[S21I_PATH]);
	struct stat st;
	if (!path || path[0] != '/' || strstr(path, "..") ||
	    stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 8) {
		snprintf(samd21_error, sizeof(samd21_error),
			 "path must be a staged SAMD21 firmware package");
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (!samd21_ota_present()) {
		snprintf(samd21_error, sizeof(samd21_error),
			 "module not answering at 0x21 (TWI1)");
		return UBUS_STATUS_NOT_SUPPORTED;
	}
	pthread_mutex_lock(&install_lock);
	int busy = install_running;
	pthread_mutex_unlock(&install_lock);
	pthread_mutex_lock(&wq_lock);
	int wq_busy = wq_running || wq_resetting;
	pthread_mutex_unlock(&wq_lock);
	pthread_mutex_lock(&samd21_lock);  /* one install at a time, any target */
	if (busy || wq_busy || samd21_running || mod_busy_global()) {
		pthread_mutex_unlock(&samd21_lock);
		snprintf(samd21_error, sizeof(samd21_error),
			 "install already in progress");
		return UBUS_STATUS_NO_DATA;         /* E_STATE */
	}
	samd21_running = 1;
	samd21_id++;
	samd21_exit = -1;
	samd21_pct = 0;
	samd21_error[0] = '\0';
	snprintf(samd21_stage, sizeof(samd21_stage), "starting");
	snprintf(samd21_path, sizeof(samd21_path), "%s", path);
	samd21_cancel_req = 0;
	pthread_mutex_unlock(&samd21_lock);

	pthread_t tid;
	if (pthread_create(&tid, NULL, samd21_worker, NULL) != 0) {
		pthread_mutex_lock(&samd21_lock);
		samd21_running = 0;
		samd21_exit = 2;
		snprintf(samd21_error, sizeof(samd21_error), "pthread_create failed");
		pthread_mutex_unlock(&samd21_lock);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	pthread_detach(tid);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	blobmsg_add_string(&b, "target", "samd21");
	blobmsg_add_u32(&b, "install_id", samd21_id);
	blobmsg_add_u64(&b, "size", (unsigned long long)st.st_size);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* ── module firmware (regoggles.ota, target "py32") ─────────────────── *
 * Install state, ota.progress events and ota.cancel are mod_ota.c's; here
 * is each module's status, the request validation and the start. */

/* mod_ota.c calls this after a module install succeeded */
void mod_file_installed(const char *path)
{
	stage_remove(path);
}

/* the board, the companion and the IO module: their own locks (the IO
 * module shares TWI1 with the camera-2 bridge) */
static int host_installs_busy(void)
{
	int busy;

	pthread_mutex_lock(&install_lock);
	busy = install_running;
	pthread_mutex_unlock(&install_lock);
	pthread_mutex_lock(&wq_lock);
	busy |= wq_running || wq_resetting;
	pthread_mutex_unlock(&wq_lock);
	pthread_mutex_lock(&samd21_lock);
	busy |= samd21_running;
	pthread_mutex_unlock(&samd21_lock);
	return busy;
}

/* the common refusal: something else is installing */
static int install_busy(struct mod_ota *m)
{
	mod_error(m, "install already in progress");
	return UBUS_STATUS_NO_DATA;             /* E_STATE */
}

static void install_reply(struct ubus_context *c, struct ubus_request_data *req,
			  struct mod_ota *m, off_t size)
{
	unsigned int id;

	pthread_mutex_lock(&m->lock);
	id = m->id;
	pthread_mutex_unlock(&m->lock);
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	blobmsg_add_string(&b, "target", m->name);
	blobmsg_add_u32(&b, "install_id", id);
	blobmsg_add_u64(&b, "size", (unsigned long long)size);
	ubus_send_reply(c, req, b.head);
}

/* ota.py32.status: what the bridge reports about itself plus the bundled
 * firmware. present=false: no module or no driver. */
static int otad_py32_status(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct mod_ota *m = &mod_py32;
	struct py32_fw st;
	struct py32_ota_st ot;
	char v[16];
	int rc = py32_fw_state(&st);
	int capable = rc == 0 && (st.boot || st.version >= PY32_FIRST_OTA_FW);

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "present", rc == 0);
	blobmsg_add_u8(&b, "bootloader", capable);
	if (rc == 0) {
		snprintf(v, sizeof v, "0x%02x", st.version);
		blobmsg_add_string(&b, "version", v);
		snprintf(v, sizeof v, "%08x", st.build);
		blobmsg_add_string(&b, "build", v);
		/* the chip's unique ID: firmware 0x53 on, absent otherwise */
		char id[32];

		if (py32_chip_id(id, sizeof id) == 0)
			blobmsg_add_string(&b, "chip_id", id);
		blobmsg_add_u8(&b, "boot", st.boot);
		char slot[2] = { st.active, 0 };
		blobmsg_add_string(&b, "slot", slot);
		blobmsg_add_string(&b, "inactive_slot", st.active == 'A' ? "B" : "A");
		void *s = blobmsg_open_table(&b, "slots");
		blobmsg_add_u8(&b, "a", st.a_valid);
		blobmsg_add_u8(&b, "b", st.b_valid);
		blobmsg_close_table(&b, s);
		blobmsg_add_u8(&b, "trial", st.trial);
		blobmsg_add_u32(&b, "strikes", st.strikes);
		blobmsg_add_u32(&b, "reset_cause", st.cause);
		if (st.boot && py32_ota_status(&ot) == 0) {
			void *u = blobmsg_open_table(&b, "upgrade");
			blobmsg_add_u32(&b, "state", ot.state);
			blobmsg_add_u32(&b, "error", ot.error);
			blobmsg_add_string(&b, "error_str", py32_ota_err_str(ot.error));
			blobmsg_add_u32(&b, "offset", ot.offset);
			blobmsg_close_table(&b, u);
		}
	}
	const struct bundled_fw *bb = bundled_get(m->name);
	if (bb) {
		unsigned bver = 0, bbuild = 0;
		int ids = py32_image_ids(bb->path, &bver, &bbuild);
		void *bt = blobmsg_open_table(&b, "bundled");

		blobmsg_add_string(&b, "version", bb->version);
		if (ids == 0) {
			snprintf(v, sizeof v, "%08x", bbuild);
			blobmsg_add_string(&b, "build", v);
		}
		blobmsg_add_string(&b, "path", bb->path);
		blobmsg_add_u8(&b, "ok", bb->ok && ids == 0);
		blobmsg_close_table(&b, bt);
		/* another version than the image ships (whether or not this
		 * module can take it: "bootloader" says that). The build is
		 * reported only: the bridge firmware embeds our git head, so
		 * every image would otherwise offer an "update" */
		blobmsg_add_u8(&b, "update_available",
			       bb->ok && ids == 0 && bver != st.version);
	}
	mod_status_tail(&b, m);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* ota.py32.install {path}: a slot image or the packed dual image; the
 * half for the inactive slot is used. Returns at once; progress on
 * ota.progress (target "py32"). Done means the new application runs and
 * confirmed itself; a rejected or rolled-back image reads failed. */
static int otad_py32_install(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct mod_ota *m = &mod_py32;
	struct blob_attr *tb[__WQI_MAX];
	struct py32_fw st;
	struct stat stt;
	int rc;

	(void)obj; (void)method;
	blobmsg_parse(wq_install_policy, __WQI_MAX, tb, blob_data(msg),
		      blob_len(msg));
	if (!tb[WQI_PATH])
		return UBUS_STATUS_INVALID_ARGUMENT;
	const char *path = blobmsg_get_string(tb[WQI_PATH]);
	if (!path || path[0] != '/' || strstr(path, "..") ||
	    stat(path, &stt) != 0 || !S_ISREG(stt.st_mode) ||
	    stt.st_size < (off_t)(PY32_HDR_SIZE + 64) ||
	    stt.st_size > (off_t)PY32_IMG_MAX_BYTES) {
		mod_error(m, "path must be a PY32 image file");
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (py32_fw_state_retry(&st, 3000) != 0) {
		mod_error(m, "the camera-2 bridge does not answer");
		return UBUS_STATUS_NOT_SUPPORTED;
	}
	if (!st.boot && st.version < PY32_FIRST_OTA_FW) {
		mod_error(m, "firmware 0x%02x has no bootloader: flash it once over SWD", st.version);
		return UBUS_STATUS_NOT_SUPPORTED;
	}
	/* one install at a time: board, companion or any module */
	if (host_installs_busy())
		return install_busy(m);
	rc = mod_install_start(m, path);
	if (rc == -2)
		return install_busy(m);
	if (rc)
		return UBUS_STATUS_UNKNOWN_ERROR;
	install_reply(c, req, m, stt.st_size);
	return 0;
}

/* ota.py32.rollback: boot the other slot at the next reset (it comes up
 * on trial and confirms itself). */
static int otad_py32_rollback(struct ubus_context *c, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	struct mod_ota *m = &mod_py32;
	struct py32_fw st;
	int busy;

	(void)obj; (void)method; (void)msg;
	pthread_mutex_lock(&m->lock);
	busy = m->running;
	pthread_mutex_unlock(&m->lock);
	if (busy)
		return UBUS_STATUS_NO_DATA;
	if (py32_fw_state_retry(&st, 3000) != 0)
		return UBUS_STATUS_NOT_SUPPORTED;
	if (st.boot || (st.active == 'A' ? !st.b_valid : !st.a_valid)) {
		mod_error(m, "no other slot to go to");
		return UBUS_STATUS_NOT_SUPPORTED;
	}
	if (py32_ctl("rollback") != 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "action", "switching_slot");
	blobmsg_add_string(&b, "slot", st.active == 'A' ? "B" : "A");
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* ── registration ────────────────────────────────────────────── */

static const struct ubus_method otad_methods[] = {
	UBUS_METHOD_NOARG("ota.status", otad_status),
	UBUS_METHOD_NOARG("ota.rollback", otad_rollback),
	UBUS_METHOD_NOARG("ota.list.local", otad_list),
	UBUS_METHOD_NOARG("ota.wq.status", otad_wq_status),
	UBUS_METHOD("ota.wq.install", otad_wq_install, wq_install_policy),
	UBUS_METHOD_NOARG("ota.samd21.status", otad_samd21_status),
	UBUS_METHOD("ota.samd21.install", otad_samd21_install, samd21_install_policy),
	UBUS_METHOD_NOARG("ota.py32.status", otad_py32_status),
	UBUS_METHOD("ota.py32.install", otad_py32_install, wq_install_policy),
	UBUS_METHOD_NOARG("ota.py32.rollback", otad_py32_rollback),
	UBUS_METHOD("ota.install.local", otad_install, install_policy),
	UBUS_METHOD("ota.cancel", otad_cancel, cancel_policy),
};

static struct ubus_object_type otad_type =
	UBUS_OBJECT_TYPE("regoggles.ota", otad_methods);

static struct ubus_object otad_obj = {
	.name = "regoggles.ota",
	.type = &otad_type,
	.methods = otad_methods,
	.n_methods = ARRAY_SIZE(otad_methods),
};

#define BOOT_CONFIRMED_PATH "/tmp/boot-confirmed"
#define BOOT_CONFIRM_MIN_UPTIME_S 30

static int uptime_sec(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	if (!f)
		return 0;
	double up = 0;
	int ok = fscanf(f, "%lf", &up);
	fclose(f);
	return ok == 1 ? (int)up : 0;
}

static int rcs_running(void)
{
	DIR *d = opendir("/proc");
	if (!d)
		return 0;
	struct dirent *de;
	int found = 0;
	while ((de = readdir(d)) != NULL) {
		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		char path[64], buf[256];
		snprintf(path, sizeof(path), "/proc/%s/cmdline", de->d_name);
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		ssize_t n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n <= 0)
			continue;
		for (ssize_t i = 0; i < n; i++)
			if (buf[i] == '\0')
				buf[i] = ' ';
		buf[n] = '\0';
		if (strstr(buf, "/etc/init.d/rcS")) {
			found = 1;
			break;
		}
	}
	closedir(d);
	return found;
}

static int gateway_http_ok(void)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return 0;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(80);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int ok = 0;
	if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
		static const char req[] =
			"GET /favicon.ico HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
		if (send(s, req, sizeof(req) - 1, 0) == (ssize_t)(sizeof(req) - 1)) {
			char resp[64];
			ssize_t n = recv(s, resp, sizeof(resp) - 1, 0);
			if (n > 12) {
				resp[n] = '\0';
				if (!strncmp(resp, "HTTP/1.", 7) &&
				    (strstr(resp, " 204") || strstr(resp, " 200")))
					ok = 1;
			}
		}
	}
	close(s);
	return ok;
}

static int env_recovery_current(int slot)
{
	char val[512];
	const char *want = slot == 'A' ? "bootA" : "bootB";
	if (env_get("boot_partition", val, sizeof(val)) != 0 || strcmp(val, want) != 0)
		return 0;
	if (env_get("switch_to_A", val, sizeof(val)) != 0 || !strstr(val, "enter_efex_to_B"))
		return 0;
	if (env_get("switch_to_B", val, sizeof(val)) != 0 || !strstr(val, "enter_efex_to_A"))
		return 0;
	if (env_get("enter_efex_to_A", val, sizeof(val)) != 0 || !strstr(val, "efex"))
		return 0;
	if (env_get("enter_efex_to_B", val, sizeof(val)) != 0 || !strstr(val, "efex"))
		return 0;
	if (env_get("setargs_mmc", val, sizeof(val)) != 0 || !strstr(val, "panic="))
		return 0;
	if (env_get("bootcmd", val, sizeof(val)) != 0 || !strstr(val, "reset"))
		return 0;
	return 1;
}

static void touch_confirmed_marker(void)
{
	int fd = open(BOOT_CONFIRMED_PATH, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
	if (fd >= 0) {
		ssize_t _r = write(fd, "ok\n", 3);
		(void)_r;
		close(fd);
	}
}

static void confirm_tick(struct uloop_timeout *t)
{
	(void)t;
	if (boot_confirmed)
		return;

	int up = uptime_sec();
	uint32_t id_auth = 0, id_sys = 0;
	int healthy = (up >= BOOT_CONFIRM_MIN_UPTIME_S) &&
		      !rcs_running() &&
		      (ubus_lookup_id(ctx, "regoggles.auth", &id_auth) == 0) &&
		      (ubus_lookup_id(ctx, "regoggles.system", &id_sys) == 0) &&
		      gateway_http_ok();

	if (!healthy) {
		confirm_streak = 0;
		uloop_timeout_set(&confirm_timer, 5000);
		return;
	}

	if (++confirm_streak < 2) {
		uloop_timeout_set(&confirm_timer, 15000);
		return;
	}

	int slot = active_slot();
	boot_confirmed = 1;
	touch_confirmed_marker();

	if (!staged_reboot) {
		if (!env_recovery_current(slot)) {
			fprintf(stderr, "otad: upgrading U-Boot recovery env for slot %c\n", slot);
			env_apply_cfg();
			set_slot_vars(slot);
		} else {
			env_set("bootcount", "0");
			env_set("upgrade_available", "1");
			set_altbootcmd(slot);
		}
	}
	fprintf(stderr, "otad: boot confirmed (slot %c, uptime %ds)\n", slot, up);
}

int main(void)
{
	regoggles_version_publish("regoggles-otad");
	signal(SIGPIPE, SIG_IGN);
	/* survive the launching shell (init or an interactive relaunch):
	 * busybox has no setsid/nohup, and the shell's exit SIGHUPs its
	 * children — board-verified 2026-08-24 (a shell-relaunched otad died
	 * the moment the adb shell exited). Same reason sensord ignores it. */
	signal(SIGHUP, SIG_IGN);
	/* uloop reaps every child of this process with waitpid(-1); the install
	 * worker waits for its own swupdate child and must not lose that race
	 * (the status is then ECHILD and a running install reads as failed) */
	uloop_handle_sigchld = false;
	uloop_init();
	stage_prune();   /* boot: what earlier uploads left behind */
	bundled_load();

	/* ubusd's socket may not exist yet when the S-scripts run at boot
	 * (observed on EVT2: S51-S53 race ubusd startup) — retry briefly
	 * instead of exiting. */
	int tries = 0;
	do {
		ctx = ubus_connect(NULL);
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "otad: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &otad_obj)) {
		fprintf(stderr, "otad: ubus_add_object failed\n"); return 1;
	}

	int slot = active_slot();
	fprintf(stderr, "otad: active slot %c (supervisor mode, swupdate)\n",
		slot);
	wq_mark_load();
	/* a reboot of ours can strand a module in its bootloader: every target
	 * goes back to its application (and reports it) */
	mod_py32.installed = mod_file_installed;
	mod_recover_all();

	/* Strict boot confirmation: only clear bootcount, re-arm altbootcmd
	 * to the opposite slot, and disarm regoggles-bootguard after uptime,
	 * rcS exit, core ubus services, and HTTP gateway liveness pass twice. */
	if (access(BOOT_CONFIRMED_PATH, F_OK) == 0)
		confirm_streak = 1;
	confirm_timer.cb = confirm_tick;
	uloop_timeout_set(&confirm_timer, 5000);

	/* ota.progress emitter (1 s, main loop; change-only) */
	progress_timer.cb = progress_tick;
	uloop_timeout_set(&progress_timer, 1000);

	uloop_run();
	ubus_free(ctx);
	uloop_done();
	return 0;
}
