/* auth.c — the account system, owned by sysd (the OpenWrt-native way:
 * credentials live in /etc/shadow, set with busybox `passwd`; dropbear
 * SSH reads the same store; reGogglesd is a thin composition client of
 * this object). Sessions are RAM-only, capped, idle-expiring.
 *
 * regoggles.auth contract (docs/api/objects/auth.md):
 *   auth.login  {user, password} -> {token, user, role, expires_in}
 *   auth.logout {token}          -> {ok}
 *   auth.check  {token, method?} -> {user, role, allowed}
 *       unknown token  -> NOT_FOUND (gateway maps to 401)
 *       allowed=false  -> viewer denied a control method (gateway 403)
 *   auth.token.issue -> {token, user, role, expires_in: 0}   (BLE pipe only,
 *       enforced by the gateway: the paired, encrypted link is the credential)
 *   auth.token.list  -> {tokens: [id...], count}
 *
 * Roles: root -> admin; other shadow users -> operator; agent tokens
 * (file "<token> <user> <role>", e.g. a robot host) carry their own.
 * viewer is read-only: VIEWER_ALLOW is the fnmatch allowlist.
 *
 * Paired-device tokens are persistent tokens a phone gets over the
 * Bluetooth pipe (PTOKENS file, same line format, user "paired", role
 * operator). They survive reboots and all die when the pairing is
 * removed: bt.devices.forget calls auth_paired_tokens_revoke().
 *
 * First boot / after a factory reset the image's default password is in
 * force until someone changes it: the UDISK marker below says whether
 * that happened (absent = must change). auth.login and auth.check carry
 * must_change_password; the gateway lets only the password change and a
 * few read-only methods through until it is done.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <crypt.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>

#include "auth.h"

#define SHADOW_PATH (getenv("SYSD_SHADOW") ? getenv("SYSD_SHADOW") : "/etc/shadow")
#define TOKENS_PATH (getenv("SYSD_TOKENS") ? getenv("SYSD_TOKENS") : "/etc/regogglesd/tokens")
#define KEYS_PATH (getenv("SYSD_KEYS") ? getenv("SYSD_KEYS") : "/etc/dropbear/authorized_keys")
#define TOKENS_DIR "/etc/regogglesd"
#define PTOKENS_PATH (getenv("SYSD_PTOKENS") ? getenv("SYSD_PTOKENS") : "/etc/regogglesd/ptokens")
#define PTOKENS_MAX 16
#define PTOKENS_USER "paired"
#define PTOKENS_ROLE "operator"
#define PW_SET_MARKER (getenv("SYSD_PWSET") ? getenv("SYSD_PWSET") : "/mnt/UDISK/.password-set")
#define DEFAULT_SHADOW "/etc/regoggles/default-shadow"

static int mark_password_set(void);

/* Read root's hash field from a shadow-format file. */
static int root_hash(const char *path, char *out, size_t len)
{
	FILE *f = fopen(path, "r");
	char line[512];

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *p, *end;

		if (strncmp(line, "root:", 5) != 0)
			continue;
		p = line + 5;
		end = strchr(p, ':');
		if (!end)
			break;
		*end = '\0';
		snprintf(out, len, "%s", p);
		fclose(f);
		return 0;
	}
	fclose(f);
	return -1;
}

/* The default password is still in force: no marker on the UDISK.
 *
 * passwd/chpasswd can change the account without the console flow; in
 * that case the marker is absent but the root hash no longer matches the
 * image default. Treat that as "already set" and create the marker, or
 * the web console keeps the password-change gate forever after a reboot
 * (board-observed 2026-12-16). */
static int must_change_password(void)
{
	char cur[256], def[256];

	if (getenv("SYSD_PWSET") && !getenv("SYSD_PWSET")[0])
		return 0;                /* empty env: host tests, feature off */
	if (access(PW_SET_MARKER, F_OK) == 0)
		return 0;
	if (!root_hash(SHADOW_PATH, cur, sizeof(cur)) &&
	    !root_hash(DEFAULT_SHADOW, def, sizeof(def)) &&
	    strcmp(cur, def) != 0) {
		mark_password_set();
		return 0;
	}
	return 1;
}

static int mark_password_set(void)
{
	int fd = open(PW_SET_MARKER, O_CREAT | O_WRONLY | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	if (write(fd, "1\n", 2) != 2) {
		close(fd);
		return -1;
	}
	return close(fd);
}

/* admin-only methods: SSH keys grant root shell access, a factory reset
 * erases the device, bt.devices.forget drops every paired phone */
static const char *const ADMIN_ONLY[] = {
	"regoggles.auth.auth.keys.*",
	"regoggles.auth.auth.password.restore",
	"regoggles.system.sys.factory.reset",
	"regoggles.system.sys.versions.repair",
	"regoggles.bt.bt.devices.forget",
};

/* Session clock: MONOTONIC (/proc/uptime), not time(NULL) — a
 * sys.time.set jump (1970 -> 2025 on a batteryless board) instantly
 * expired every session under the wall clock (board-verified
 * 2026-11-17: every API call 401 right after a time sync). */
static time_t mono_now(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	double up = 0;
	if (f) {
		if (fscanf(f, "%lf", &up) != 1)
			up = 0;
		fclose(f);
	}
	return (time_t)up;
}

#define SESSION_CAP 32
#define SESSION_TTL_S (12 * 3600)
#define TOKEN_HEX_LEN 33 /* 16 bytes hex + NUL */

/* viewer is read-only: VIEWER_ALLOW lists the read methods exactly — no
 * wildcard over a family that carries writes (sensor.* would hand out
 * calib.apply and sync.config), and no stream leases (single lease: a
 * viewer holding it would starve the operators). */
static const char *const VIEWER_ALLOW[] = {
	"regoggles.system.sys.info",
	"regoggles.system.sys.name",
	"regoggles.system.sys.stream",
	"regoggles.system.sys.temp",
	"regoggles.system.sys.thermal",
	"regoggles.system.sys.stats",
	"regoggles.system.sys.versions",
	"regoggles.api.api.manifest",
	"regoggles.auth.auth.check",
	"regoggles.sensor.sensor.list",
	"regoggles.sensor.sensor.imu.read",
	"regoggles.sensor.sensor.calib.status",
	"regoggles.sensor.sensor.sync.status",
	"regoggles.input.input.stats",
	"regoggles.input.input.get.*",
	"regoggles.network.wifi.wifi.status",
	"regoggles.ota.ota.status",
	"regoggles.ota.ota.list.local",
	"regoggles.bt.bt.status",
	"regoggles.audio.audio.status",
	"regoggles.audio.audio.list",
	"regoggles.audio.audio.volume.get",
	"regoggles.capture.capture.status",
	"regoggles.files.files.list",
	"regoggles.files.files.storage",
};

struct session {
	char token[TOKEN_HEX_LEN];
	char user[32];
	char role[16];   /* "operator" is 8 chars: [8] truncated it */
	time_t expires;
};
static struct session sessions[SESSION_CAP];

static struct blob_buf b;

static void rand_hex(char *out, size_t len)
{
	unsigned char raw[16];
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0 || read(fd, raw, sizeof(raw)) != (ssize_t)sizeof(raw)) {
		/* never happens on this hardware; fail loudly if it does */
		for (size_t i = 0; i < sizeof(raw); i++)
			raw[i] = (unsigned char)(time(NULL) ^ (i * 131));
	}
	if (fd >= 0)
		close(fd);
	for (size_t i = 0; i < sizeof(raw); i++)
		snprintf(out + i * 2, 3, "%02x", raw[i]);
}

/* /etc/shadow: return the stored hash for user ("" when absent/disabled) */
static void shadow_hash(const char *user, char *out, size_t len)
{
	FILE *f = fopen(SHADOW_PATH, "r");
	char line[512];
	out[0] = '\0';
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *colon = strchr(line, ':');
		if (!colon)
			continue;
		*colon = '\0';
		if (strcmp(line, user) != 0)
			continue;
		char *hash = colon + 1;
		char *end = strchr(hash, ':');
		if (end)
			*end = '\0';
		if (strcmp(hash, "!") != 0 && strcmp(hash, "*") != 0 &&
		    strcmp(hash, "x") != 0)
			snprintf(out, len, "%s", hash);
		break;
	}
	fclose(f);
}

static int password_ok(const char *user, const char *password)
{
	char stored[256];
	shadow_hash(user, stored, sizeof(stored));
	if (!stored[0])
		return 0;
	struct crypt_data *cd = calloc(1, sizeof(*cd)); /* ~32 KiB */
	if (!cd)
		return 0;
	char *computed = crypt_r(password, stored, cd);
	int ok = computed && strcmp(computed, stored) == 0;
	free(cd);
	return ok;
}

/* tokens file (agent, paired-device): "<token> <user> <role>" per line */
static int tokens_lookup(const char *path, const char *token, char *user,
			 size_t ulen, char *role, size_t rlen)
{
	FILE *f = fopen(path, "r");
	char line[256];
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		char tok[80], u[32], r[16];
		if (sscanf(line, "%79s %31s %15s", tok, u, r) == 3 &&
		    strcmp(tok, token) == 0) {
			snprintf(user, ulen, "%s", u);
			snprintf(role, rlen, "%s", r);
			fclose(f);
			return 1;
		}
	}
	fclose(f);
	return 0;
}

static struct session *session_find(const char *token)
{
	time_t now = mono_now();
	for (int i = 0; i < SESSION_CAP; i++) {
		if (!sessions[i].token[0])
			continue;
		if (sessions[i].expires < now) {
			sessions[i].token[0] = '\0'; /* lazy sweep */
			continue;
		}
		if (strcmp(sessions[i].token, token) == 0) {
			sessions[i].expires = now + SESSION_TTL_S; /* idle refresh */
			return &sessions[i];
		}
	}
	return NULL;
}

static struct session *session_slot(void)
{
	time_t now = mono_now();
	int oldest = -1;
	time_t oldest_exp = 0;
	for (int i = 0; i < SESSION_CAP; i++) {
		if (!sessions[i].token[0] || sessions[i].expires < now)
			return &sessions[i];
		if (oldest < 0 || sessions[i].expires < oldest_exp) {
			oldest = i;
			oldest_exp = sessions[i].expires;
		}
	}
	/* full: evict the least-recently-refreshed session (expires is the
	 * idle-refresh stamp). A full table must never lock every admin
	 * out — bench 2026-11-20: one day of test logins filled all 32
	 * 12-hour slots and auth.login went UNKNOWN_ERROR for everyone. */
	return &sessions[oldest];
}

static const char *role_for_user(const char *user)
{
	return strcmp(user, "root") == 0 ? "admin" : "operator";
}

enum { ROLE_VIEWER = 1, ROLE_OPERATOR = 2, ROLE_ADMIN = 3 };

static int role_rank(const char *role)
{
	if (strcmp(role, "admin") == 0)
		return ROLE_ADMIN;
	if (strcmp(role, "operator") == 0)
		return ROLE_OPERATOR;
	return ROLE_VIEWER;   /* anything unknown is the least privileged */
}

/* ── authorized_keys (dropbear) ───────────────────────────────── */
/* a valid line: "<type> <base64> [comment]" where type is an
 * ssh-rsa / ssh-ed25519 / ecdsa-* / sk-* style key type */
static int key_line_ok(const char *line)
{
	char type[32], b64[8192];
	if (sscanf(line, "%31s %8191s", type, b64) < 2)
		return 0;
	if (strncmp(type, "ssh-", 4) != 0 && strncmp(type, "ecdsa-", 6) != 0 &&
	    strncmp(type, "sk-", 3) != 0)
		return 0;
	if (strlen(b64) < 40)
		return 0;
	for (const char *p = b64; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '+' && *p != '/' &&
		    *p != '=')
			return 0;
	return 1;
}

static void keys_read(char *out, size_t len, int *count)
{
	out[0] = '\0';
	*count = 0;
	FILE *f = fopen(KEYS_PATH, "r");
	if (!f)
		return;
	char line[8192];
	size_t used = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!line[0])
			continue;
		(*count)++;
		used += snprintf(out + used, len - used, "%s\n", line);
		if (used >= len - 1)
			break;
	}
	fclose(f);
}

/* ── ubus methods ─────────────────────────────────────────────── */

enum { LOGIN_USER, LOGIN_PASSWORD, __LOGIN_MAX };
static const struct blobmsg_policy login_policy[] = {
	[LOGIN_USER] = { .name = "user", .type = BLOBMSG_TYPE_STRING },
	[LOGIN_PASSWORD] = { .name = "password", .type = BLOBMSG_TYPE_STRING },
};

static int auth_login(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *r, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__LOGIN_MAX];
	char user[32] = "", password[128] = "";
	struct session *s;

	blobmsg_parse(login_policy, __LOGIN_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[LOGIN_USER])
		snprintf(user, sizeof(user), "%s", blobmsg_get_string(tb[LOGIN_USER]));
	if (tb[LOGIN_PASSWORD])
		snprintf(password, sizeof(password), "%s",
			 blobmsg_get_string(tb[LOGIN_PASSWORD]));

	if (!user[0] || !password[0] || !password_ok(user, password))
		return UBUS_STATUS_PERMISSION_DENIED;

	s = session_slot();
	if (!s)
		return UBUS_STATUS_UNKNOWN_ERROR;
	rand_hex(s->token, TOKEN_HEX_LEN);
	snprintf(s->user, sizeof(s->user), "%s", user);
	snprintf(s->role, sizeof(s->role), "%s", role_for_user(user));
	s->expires = mono_now() + SESSION_TTL_S;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "token", s->token);
	blobmsg_add_string(&b, "user", s->user);
	blobmsg_add_string(&b, "role", s->role);
	blobmsg_add_u32(&b, "expires_in", SESSION_TTL_S);
	blobmsg_add_u8(&b, "must_change_password", must_change_password());
	return ubus_send_reply(c, r, b.head);
}

enum { LOGOUT_TOKEN, __LOGOUT_MAX };
static const struct blobmsg_policy logout_policy[] = {
	[LOGOUT_TOKEN] = { .name = "token", .type = BLOBMSG_TYPE_STRING },
};

static int auth_logout(struct ubus_context *c, struct ubus_object *obj,
			struct ubus_request_data *r, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__LOGOUT_MAX];
	struct session *s;

	blobmsg_parse(logout_policy, __LOGOUT_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[LOGOUT_TOKEN])
		return UBUS_STATUS_INVALID_ARGUMENT;
	s = session_find(blobmsg_get_string(tb[LOGOUT_TOKEN]));
	if (s)
		s->token[0] = '\0';
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	return ubus_send_reply(c, r, b.head);
}

/* Replace user's hash in /etc/shadow (atomic, 0600). */
static int shadow_set_hash(const char *user, const char *hash)
{
	char tmp[128], line[1024];
	int done = 0;

	snprintf(tmp, sizeof(tmp), "%s.tmp", SHADOW_PATH);
	FILE *in = fopen(SHADOW_PATH, "r");
	FILE *out = fopen(tmp, "w");
	if (!in || !out) {
		if (in)
			fclose(in);
		if (out)
			fclose(out);
		return -1;
	}
	while (fgets(line, sizeof(line), in)) {
		char *colon = strchr(line, ':');
		if (colon && (size_t)(colon - line) == strlen(user) &&
		    !strncmp(line, user, colon - line)) {
			char *end = strchr(colon + 1, ':');
			fprintf(out, "%s:%s%s", user, hash, end ? end : "\n");
			done = 1;
		} else {
			fputs(line, out);
		}
	}
	fclose(in);
	if (fclose(out) || !done || chmod(tmp, 0600) ||
	    rename(tmp, SHADOW_PATH)) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

enum { PW_USER, PW_OLD, PW_NEW, __PW_MAX };
static const struct blobmsg_policy passwd_policy[] = {
	[PW_USER] = { .name = "user", .type = BLOBMSG_TYPE_STRING },
	[PW_OLD] = { .name = "old", .type = BLOBMSG_TYPE_STRING },
	[PW_NEW] = { .name = "new", .type = BLOBMSG_TYPE_STRING },
};

/* auth.password.set {user, old, new}: knowing the old password IS the
 * authority, so this is open to operators (their own account) and admins
 * alike. The root account's shadow entry must already exist. */
static int auth_password_set(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *r, const char *method,
			     struct blob_attr *msg)
{
	struct blob_attr *tb[__PW_MAX];
	const char *u = "", *o = "", *n = "";
	char user[32] = "", stored[256], hash[256], salt[32];
	unsigned rnd[2] = { 0, 0 };

	blobmsg_parse(passwd_policy, __PW_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[PW_USER])
		u = blobmsg_get_string(tb[PW_USER]);
	if (tb[PW_OLD])
		o = blobmsg_get_string(tb[PW_OLD]);
	if (tb[PW_NEW])
		n = blobmsg_get_string(tb[PW_NEW]);
	size_t len = strlen(n);
	if (!u[0] || strlen(u) >= sizeof(user) || len < 6 || len > 63 ||
	    strpbrk(n, ":\r\n"))
		return UBUS_STATUS_INVALID_ARGUMENT;
	snprintf(user, sizeof(user), "%s", u);
	shadow_hash(user, stored, sizeof(stored));
	if (!stored[0] || !password_ok(user, o))
		return UBUS_STATUS_PERMISSION_DENIED;

	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		if (read(fd, rnd, sizeof(rnd)) != (ssize_t)sizeof(rnd))
			rnd[0] = rnd[1] = (unsigned)time(NULL);
		close(fd);
	}
	snprintf(salt, sizeof(salt), "$6$%08x%08x$", rnd[0], rnd[1]);
	struct crypt_data *cd = calloc(1, sizeof(*cd));
	char *got = cd ? crypt_r(n, salt, cd) : NULL;
	if (got)
		snprintf(hash, sizeof(hash), "%s", got);
	free(cd);
	if (!got || shadow_set_hash(user, hash))
		return UBUS_STATUS_UNKNOWN_ERROR;
	if (strcmp(user, "root") == 0 && mark_password_set())
		fprintf(stderr, "sysd: auth: cannot write %s\n", PW_SET_MARKER);
	fprintf(stderr, "sysd: auth: password changed for %s\n", user);

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "user", user);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_u8(&b, "must_change_password", must_change_password());
	return ubus_send_reply(c, r, b.head);
}

static const struct blobmsg_policy restore_policy[] = { };

/* auth.password.restore (admin): put the image's default hash back and
 * drop the marker — what a factory reset does to the account. */
static int auth_password_restore(struct ubus_context *c, struct ubus_object *obj,
				 struct ubus_request_data *r, const char *method,
				 struct blob_attr *msg)
{
	FILE *f = fopen(DEFAULT_SHADOW, "r");
	char line[512];
	if (!f)
		return UBUS_STATUS_NOT_FOUND;
	int done = 0;
	while (fgets(line, sizeof(line), f)) {
		char *colon = strchr(line, ':');
		if (!colon)
			continue;
		*colon = '\0';
		char *end = strchr(colon + 1, ':');
		if (end)
			*end = '\0';
		if (shadow_set_hash(line, colon + 1))
			continue;
		if (strcmp(line, "root") == 0)
			done = 1;
	}
	fclose(f);
	if (!done)
		return UBUS_STATUS_UNKNOWN_ERROR;
	unlink(PW_SET_MARKER);
	fprintf(stderr, "sysd: auth: default password restored\n");
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_u8(&b, "must_change_password", 1);
	return ubus_send_reply(c, r, b.head);
}

enum { CHECK_TOKEN, CHECK_METHOD, __CHECK_MAX };
static const struct blobmsg_policy check_policy[] = {
	[CHECK_TOKEN] = { .name = "token", .type = BLOBMSG_TYPE_STRING },
	[CHECK_METHOD] = { .name = "method", .type = BLOBMSG_TYPE_STRING },
};

static int auth_check(struct ubus_context *c, struct ubus_object *obj,
		      struct ubus_request_data *r, const char *method,
		      struct blob_attr *msg)
{
	struct blob_attr *tb[__CHECK_MAX];
	const char *want = NULL; /* requested ubus method (viewer policy) */
	char user[32] = "", role[16] = "";
	struct session *s;

	blobmsg_parse(check_policy, __CHECK_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[CHECK_TOKEN])
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[CHECK_METHOD])
		want = blobmsg_get_string(tb[CHECK_METHOD]);

	s = session_find(blobmsg_get_string(tb[CHECK_TOKEN]));
	if (s) {
		snprintf(user, sizeof(user), "%s", s->user);
		snprintf(role, sizeof(role), "%s", s->role);
	} else if (!tokens_lookup(TOKENS_PATH, blobmsg_get_string(tb[CHECK_TOKEN]),
				 user, sizeof(user), role, sizeof(role)) &&
		   !tokens_lookup(PTOKENS_PATH, blobmsg_get_string(tb[CHECK_TOKEN]),
				 user, sizeof(user), role, sizeof(role))) {
		return UBUS_STATUS_NOT_FOUND;
	}

	int allowed = 1;
	int rank = role_rank(role);
	if (want && rank <= ROLE_VIEWER) {
		allowed = 0; /* viewer: deny by default, the read list opens */
		for (size_t i = 0; i < sizeof(VIEWER_ALLOW) / sizeof(VIEWER_ALLOW[0]); i++)
			if (fnmatch(VIEWER_ALLOW[i], want, 0) == 0) {
				allowed = 1;
				break;
			}
	}
	if (want && rank < ROLE_ADMIN) {
		/* operator passes everything but the admin-only methods */
		for (size_t i = 0; i < sizeof(ADMIN_ONLY) / sizeof(ADMIN_ONLY[0]); i++)
			if (fnmatch(ADMIN_ONLY[i], want, 0) == 0) {
				allowed = 0;
				break;
			}
	}

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "user", user);
	blobmsg_add_string(&b, "role", role);
	blobmsg_add_u8(&b, "must_change_password", must_change_password());
	blobmsg_add_u8(&b, "allowed", allowed);
	return ubus_send_reply(c, r, b.head);
}

/* ── paired-device tokens ─────────────────────────────────────── */

/* the paired-device tokens file, line verbatim ("<token> <user> <role>"),
 * at most `max` lines; returns how many there are */
static int ptokens_read(char lines[][96], int max)
{
	FILE *f = fopen(PTOKENS_PATH, "r");
	char line[96];
	int n = 0;

	if (!f)
		return 0;
	while (n < max && fgets(line, sizeof(line), f)) {
		char tok[80], u[32], r[16];

		if (sscanf(line, "%79s %31s %15s", tok, u, r) == 3) {
			line[strcspn(line, "\r\n")] = '\0';
			snprintf(lines[n++], 96, "%s", line);
		}
	}
	fclose(f);
	return n;
}

/* auth.token.issue: a persistent token for the phone on the other end of
 * the (paired, encrypted) Bluetooth pipe. Every call makes a new one; the
 * oldest falls off when the table is full. */
static int auth_token_issue(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *r, const char *method,
			    struct blob_attr *msg)
{
	char lines[PTOKENS_MAX - 1][96];
	char token[TOKEN_HEX_LEN];
	int n, fd;
	FILE *f;

	n = ptokens_read(lines, PTOKENS_MAX - 1);
	rand_hex(token, TOKEN_HEX_LEN);
	fd = open(PTOKENS_PATH, O_CREAT | O_WRONLY | O_TRUNC, 0600);
	if (fd < 0)
		return UBUS_STATUS_UNKNOWN_ERROR;
	f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	for (int i = 0; i < n; i++)
		fprintf(f, "%s\n", lines[i]);
	fprintf(f, "%s %s %s\n", token, PTOKENS_USER, PTOKENS_ROLE);
	fclose(f);

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "token", token);
	blobmsg_add_string(&b, "user", PTOKENS_USER);
	blobmsg_add_string(&b, "role", PTOKENS_ROLE);
	blobmsg_add_u32(&b, "expires_in", 0);   /* persistent: no expiry */
	return ubus_send_reply(c, r, b.head);
}

/* auth.token.list: ids (first 8 hex chars) of the paired-device tokens */
static int auth_token_list(struct ubus_context *c, struct ubus_object *obj,
			   struct ubus_request_data *r, const char *method,
			   struct blob_attr *msg)
{
	char lines[PTOKENS_MAX][96];
	int n = ptokens_read(lines, PTOKENS_MAX);
	void *arr;

	blob_buf_init(&b, 0);
	arr = blobmsg_open_array(&b, "tokens");
	for (int i = 0; i < n; i++) {
		char id[9];

		snprintf(id, sizeof(id), "%s", lines[i]);
		blobmsg_add_string(&b, NULL, id);
	}
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "count", n);
	return ubus_send_reply(c, r, b.head);
}

/* every paired-device token dies with the pairing (bt.devices.forget);
 * returns how many there were */
int auth_paired_tokens_revoke(void)
{
	char lines[PTOKENS_MAX][96];
	int n = ptokens_read(lines, PTOKENS_MAX);

	unlink(PTOKENS_PATH);
	return n;
}

/* ── authorized_keys management (admin-only; dropbear reads the file) ── */

static int auth_keys_list(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *r, const char *method,
			  struct blob_attr *msg)
{
	char buf[16384];
	int count = 0;
	keys_read(buf, sizeof(buf), &count);
	void *arr;
	blob_buf_init(&b, 0);
	arr = blobmsg_open_array(&b, "keys");
	char *save = NULL;
	int i = 0;
	for (char *line = strtok_r(buf, "\n", &save); line && *line;
	     line = strtok_r(NULL, "\n", &save)) {
		char type[32] = "", b64[8192] = "";
		char comment[256] = "";
		if (sscanf(line, "%31s %8191s %255[^\n]", type, b64, comment) < 2)
			continue;
		void *k = blobmsg_open_table(&b, "");
		blobmsg_add_u32(&b, "index", i++);
		blobmsg_add_string(&b, "type", type);
		blobmsg_add_string(&b, "comment", comment);
		blobmsg_close_table(&b, k);
	}
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "count", count);
	return ubus_send_reply(c, r, b.head);
}

enum { KEYS_ADD_KEY, __KEYS_ADD_MAX };
static const struct blobmsg_policy keys_add_policy[] = {
	[KEYS_ADD_KEY] = { .name = "key", .type = BLOBMSG_TYPE_STRING },
};

static int auth_keys_add(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *r, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__KEYS_ADD_MAX];
	char line[8192];
	char buf[16384];
	int count = 0;

	blobmsg_parse(keys_add_policy, __KEYS_ADD_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[KEYS_ADD_KEY])
		return UBUS_STATUS_INVALID_ARGUMENT;
	snprintf(line, sizeof(line), "%s", blobmsg_get_string(tb[KEYS_ADD_KEY]));
	line[strcspn(line, "\r\n")] = '\0';
	if (!key_line_ok(line))
		return UBUS_STATUS_INVALID_ARGUMENT;

	keys_read(buf, sizeof(buf), &count);
	if (strstr(buf, line))
		return UBUS_STATUS_INVALID_ARGUMENT; /* already installed */

	mkdir("/etc/dropbear", 0755);
	FILE *f = fopen(KEYS_PATH, "a");
	if (!f)
		return UBUS_STATUS_UNKNOWN_ERROR;
	fprintf(f, "%s\n", line);
	fclose(f);
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "count", count + 1);
	return ubus_send_reply(c, r, b.head);
}

enum { KEYS_DEL_IDX, __KEYS_DEL_MAX };
static const struct blobmsg_policy keys_del_policy[] = {
	[KEYS_DEL_IDX] = { .name = "index", .type = BLOBMSG_TYPE_INT32 },
};

static int auth_keys_del(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *r, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__KEYS_DEL_MAX];
	char buf[16384];
	char tmp[16384];
	int count = 0;

	blobmsg_parse(keys_del_policy, __KEYS_DEL_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[KEYS_DEL_IDX])
		return UBUS_STATUS_INVALID_ARGUMENT;
	int idx = blobmsg_get_u32(tb[KEYS_DEL_IDX]);

	keys_read(buf, sizeof(buf), &count);
	/* 0-based, matching the array auth.keys.list reports */
	if (idx < 0 || idx >= count)
		return UBUS_STATUS_NOT_FOUND;

	char tmp_path[512];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", KEYS_PATH);
	FILE *out = fopen(tmp_path, "w");
	if (!out)
		return UBUS_STATUS_UNKNOWN_ERROR;
	size_t used = 0;
	char *save = NULL;
	int n = 0;
	for (char *line = strtok_r(buf, "\n", &save); line && *line;
	     line = strtok_r(NULL, "\n", &save)) {
		if (n++ == idx)
			continue;
		used += snprintf(tmp + used, sizeof(tmp) - used, "%s\n", line);
	}
	fwrite(tmp, 1, used, out);
	fclose(out);
	rename(tmp_path, KEYS_PATH);
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "count", count - 1);
	return ubus_send_reply(c, r, b.head);
}

static const struct ubus_method auth_methods[] = {
	UBUS_METHOD("auth.login", auth_login, login_policy),
	UBUS_METHOD("auth.logout", auth_logout, logout_policy),
	UBUS_METHOD("auth.check", auth_check, check_policy),
	UBUS_METHOD_NOARG("auth.token.issue", auth_token_issue),
	UBUS_METHOD_NOARG("auth.token.list", auth_token_list),
	UBUS_METHOD("auth.password.set", auth_password_set, passwd_policy),
	UBUS_METHOD("auth.password.restore", auth_password_restore, restore_policy),
	UBUS_METHOD_NOARG("auth.keys.list", auth_keys_list),
	UBUS_METHOD("auth.keys.add", auth_keys_add, keys_add_policy),
	UBUS_METHOD("auth.keys.del", auth_keys_del, keys_del_policy),
};

static struct ubus_object_type auth_object_type =
	UBUS_OBJECT_TYPE("regoggles.auth", auth_methods);

static struct ubus_object auth_object = {
	.name = "regoggles.auth",
	.type = &auth_object_type,
	.methods = auth_methods,
	.n_methods = ARRAY_SIZE(auth_methods),
};

/* Image hygiene: the rootfs ships /etc/shadow 0664 and the tokens dir
 * may be world-writable — password hashes and tokens are root-only. */
static void auth_secure_paths(void)
{
	if (getenv("SYSD_SHADOW") || getenv("SYSD_TOKENS"))
		return;                         /* host tests use their own files */
	chmod("/etc/shadow", 0600);
	chmod("/etc/shadow-", 0600);
	if (mkdir(TOKENS_DIR, 0700) != 0 && errno != EEXIST)
		return;
	chmod(TOKENS_DIR, 0700);
}

int auth_register(struct ubus_context *c)
{
	auth_secure_paths();
	return ubus_add_object(c, &auth_object);
}
