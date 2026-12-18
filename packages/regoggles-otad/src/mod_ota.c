/*
 * mod_ota.c — the shared half of the PY32 firmware upgrade: install state,
 * ota.progress events, cancel, the status tail. The hardware sequence
 * is py32_ota.c's.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "mod_ota.h"
#include "py32_ota.h"

struct mod_ota mod_py32 = {
	.name = "py32", .label = "camera-2 bridge",
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.exit_code = MOD_EXIT_NONE, .ev_pct = -1,
	.image_ids = py32_image_ids, .upgrade = py32_upgrade, .settle = py32_abort_idle,
};

struct mod_ota *const mod_targets[MOD_TARGETS_COUNT] = { &mod_py32 };

void mod_error(struct mod_ota *m, const char *fmt, ...)
{
	va_list ap;

	pthread_mutex_lock(&m->lock);
	va_start(ap, fmt);
	vsnprintf(m->error, sizeof(m->error), fmt, ap);
	va_end(ap);
	pthread_mutex_unlock(&m->lock);
}

const char *mod_state_str(struct mod_ota *m)
{
	if (m->running)
		return "installing";
	if (m->exit_code == MOD_EXIT_DONE)
		return "done";
	if (m->exit_code == MOD_EXIT_FAILED)
		return "failed";
	return "idle";
}

/* the caller holds the target's lock */
static int busy_with(struct mod_ota *m, const char *path)
{
	return m->running && !strcmp(m->path, path);
}

int mod_is_busy_with(struct mod_ota *me, const char *path)
{
	int busy = 0;

	for (int i = 0; i < MOD_TARGETS_COUNT; i++) {
		struct mod_ota *m = mod_targets[i];

		if (m == me)
			continue;
		pthread_mutex_lock(&m->lock);
		busy |= busy_with(m, path);
		pthread_mutex_unlock(&m->lock);
	}
	return busy;
}

int mod_any_running(struct mod_ota *me)
{
	int running = 0;

	for (int i = 0; i < MOD_TARGETS_COUNT; i++) {
		struct mod_ota *m = mod_targets[i];

		if (m == me)
			continue;
		pthread_mutex_lock(&m->lock);
		running |= m->running;
		pthread_mutex_unlock(&m->lock);
	}
	return running;
}

int mod_cancel_one(struct mod_ota *m, unsigned int id)
{
	pthread_mutex_lock(&m->lock);
	if (m->running && id == m->id) {
		m->cancel_req = 1;
		pthread_mutex_unlock(&m->lock);
		return 1;
	}
	pthread_mutex_unlock(&m->lock);
	return 0;
}

void mod_progress_cb(void *arg, int pct, const char *stage)
{
	struct mod_ota *m = arg;

	pthread_mutex_lock(&m->lock);
	m->pct = pct;
	snprintf(m->stage, sizeof(m->stage), "%s", stage);
	pthread_mutex_unlock(&m->lock);
}

static void *mod_worker(void *arg)
{
	struct mod_ota *m = arg;
	char err[256];
	int rc;

	rc = m->upgrade(m->path, &m->cancel_req, mod_progress_cb, m, err, sizeof err);
	/* never leave the module parked in its bootloader after a failure — and
	 * do it while still "installing", so the next install cannot start
	 * before the module has settled */
	if (rc != 0)
		m->settle();
	pthread_mutex_lock(&m->lock);
	m->exit_code = rc == 0 ? MOD_EXIT_DONE : MOD_EXIT_FAILED;
	snprintf(m->error, sizeof(m->error), "%s", err);
	snprintf(m->stage, sizeof(m->stage), "%s", rc == 0 ? "confirmed" : "failed");
	m->running = 0;
	pthread_mutex_unlock(&m->lock);
	if (rc == 0 && m->installed)
		m->installed(m->path);
	fprintf(stderr, "otad: %s install -> %s%s%s\n", m->name,
		rc == 0 ? "done" : "failed", rc ? ": " : "", rc ? err : "");
	return NULL;
}

/* the state is set and the thread started under the caller's sequence;
 * on a thread failure the state reads failed */
static pthread_mutex_t mod_admission = PTHREAD_MUTEX_INITIALIZER;

int mod_busy_global(void)
{
	int running = 0;

	for (int i = 0; i < MOD_TARGETS_COUNT; i++) {
		struct mod_ota *m = mod_targets[i];

		pthread_mutex_lock(&m->lock);
		running |= m->running;
		pthread_mutex_unlock(&m->lock);
	}
	return running;
}

int mod_install_start(struct mod_ota *m, const char *path)
{
	pthread_t tid;

	/* the modules share one bus: never two of them in flash at once */
	pthread_mutex_lock(&mod_admission);
	if (mod_busy_global()) {
		pthread_mutex_unlock(&mod_admission);
		return -2;
	}
	pthread_mutex_lock(&m->lock);
	m->running = 1;
	m->id++;
	m->exit_code = MOD_EXIT_NONE;
	m->pct = 0;
	m->error[0] = '\0';
	snprintf(m->stage, sizeof(m->stage), "starting");
	snprintf(m->path, sizeof(m->path), "%s", path);
	m->cancel_req = 0;
	pthread_mutex_unlock(&m->lock);
	pthread_mutex_unlock(&mod_admission);

	if (pthread_create(&tid, NULL, mod_worker, m) != 0) {
		pthread_mutex_lock(&m->lock);
		m->running = 0;
		m->exit_code = MOD_EXIT_FAILED;
		snprintf(m->error, sizeof(m->error), "pthread_create failed");
		pthread_mutex_unlock(&m->lock);
		return -1;
	}
	pthread_detach(tid);
	return 0;
}

/* one event per change, same shape for every target */
void mod_progress_tick(struct ubus_context *ctx, struct blob_buf *b)
{
	for (int i = 0; i < MOD_TARGETS_COUNT; i++) {
		struct mod_ota *m = mod_targets[i];
		unsigned int id;
		int pct;
		char state[16];

		pthread_mutex_lock(&m->lock);
		id = m->id;
		pct = m->pct;
		snprintf(state, sizeof(state), "%s", mod_state_str(m));
		pthread_mutex_unlock(&m->lock);
		if (id == m->ev_id && strcmp(state, m->ev_state) == 0 && pct == m->ev_pct)
			continue;
		blob_buf_init(b, 0);
		blobmsg_add_string(b, "target", m->name);
		blobmsg_add_u32(b, "install_id", id);
		blobmsg_add_string(b, "state", state);
		blobmsg_add_u32(b, "pct", pct);
		ubus_send_event(ctx, "ota.progress", b->head);
		m->ev_id = id;
		snprintf(m->ev_state, sizeof(m->ev_state), "%s", state);
		m->ev_pct = pct;
	}
}

/* the "install" block every target's status ends with */
void mod_status_tail(struct blob_buf *b, struct mod_ota *m)
{
	pthread_mutex_lock(&m->lock);
	void *t = blobmsg_open_table(b, "install");
	blobmsg_add_string(b, "state", mod_state_str(m));
	blobmsg_add_u32(b, "install_id", m->id);
	blobmsg_add_u32(b, "pct", m->pct);
	if (m->stage[0])
		blobmsg_add_string(b, "stage", m->stage);
	if (m->error[0])
		blobmsg_add_string(b, "error", m->error);
	blobmsg_close_table(b, t);
	pthread_mutex_unlock(&m->lock);
}

/* otad starting: a module left in its bootloader by a dead install goes back
 * to its application (each target knows how) */
void mod_recover_all(void)
{
	for (int i = 0; i < MOD_TARGETS_COUNT; i++) {
		struct mod_ota *m = mod_targets[i];

		if (m->settle() == 0)
			fprintf(stderr, "otad: %s was left without its application by an interrupted upgrade - brought back\n",
				m->label);
	}
}
