#ifndef MOD_OTA_H
#define MOD_OTA_H

/*
 * The shared half of a module firmware upgrade (the PY32 camera-2 bridge,
 * driven through its kernel driver's sysfs): the install state, the
 * ota.progress events (target = name), ota.cancel, the mutual exclusion
 * with every other install, and the status tail. The hardware sequence is
 * the target's own. Nothing is persisted: a module confirms its own boot
 * and the result is read back from its registers.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <libubox/blobmsg.h>
#include <libubus.h>

struct mod_ota {
	const char *name;		/* event target, bundle target */
	const char *label;		/* messages */
	pthread_mutex_t lock;
	int running;
	int exit_code;			/* -1 none, 0 done, 2 failed */
	int pct;
	unsigned int id;
	char stage[32];
	char error[256];
	char path[512];
	volatile int cancel_req;
	unsigned int ev_id;		/* the last event sent */
	char ev_state[16];
	int ev_pct;

	/* the packed image's version and build (the file the image ships) */
	int (*image_ids)(const char *path, unsigned *version, unsigned *build);
	/* the whole upgrade; 0 once the new application runs */
	int (*upgrade)(const char *path, volatile int *cancel,
		       void (*cb)(void *, int, const char *), void *arg,
		       char *errmsg, size_t len);
	/* after a failure / at startup: a module that an interrupted upgrade
	 * left in its bootloader, or an image that never shows up, back to its
	 * application; 0 = it was brought back */
	int (*settle)(void);
	/* after a success: an uploaded file is removed here (otad.c) */
	void (*installed)(const char *path);
};

extern struct mod_ota mod_py32;
#define MOD_TARGETS_COUNT 1
extern struct mod_ota *const mod_targets[MOD_TARGETS_COUNT];

#define MOD_EXIT_NONE	-1
#define MOD_EXIT_DONE	0
#define MOD_EXIT_FAILED	2

/* the reason a refused request gives; the next status read reports it */
void mod_error(struct mod_ota *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

const char *mod_state_str(struct mod_ota *m);
int mod_is_busy_with(struct mod_ota *me, const char *path);	/* any target installing this file */
int mod_any_running(struct mod_ota *me);				/* another target is installing */
int mod_cancel_one(struct mod_ota *m, unsigned int id);		/* 1: cancel requested */
/* 0 started; -1 the thread could not start; -2 this or another module is
 * already being installed (checked and set under one lock) */
int mod_install_start(struct mod_ota *m, const char *path);
void mod_progress_tick(struct ubus_context *ctx, struct blob_buf *b);
void mod_status_tail(struct blob_buf *b, struct mod_ota *m);
void mod_recover_all(void);					/* at startup */
int mod_busy_global(void);					/* any module install running */
void mod_progress_cb(void *arg, int pct, const char *stage);	/* arg = the target */

#endif
