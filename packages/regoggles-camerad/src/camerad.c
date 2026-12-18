/* camerad — reGoggles camera control plane.
 * Owns NOTHING in the media path itself: it spawns and supervises the
 * media-pipeline process (the merged single-process pipeline per
 * docs/guides/camera.md) and exposes the camera
 * service contract over ubus (regoggles.camera).
 *
 * Why a separate always-alive process (design §1): on this board the
 * only proven reset for a wedged VI/VENC pipeline is process death —
 * the control plane must survive to respawn it.
 *
 * C1: presence law, supervision (respawn ladder, stream events).
 * C2: full session shape — main/sub/sinks parameter assembly, the
 * resource rule ("an unselected sink never gets its encoder/muxer
 * built"), session ids. C4: the webrtc sink is live (in-process
 * libpeer in media-pipeline). C5: the video track of a capture session
 * (camera.record.*: MP4 sink in media-pipeline into a session dir the
 * caller owns — regogglesd's capture orchestrator writes session.json).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <ctype.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <linux/i2c-dev.h>
#include <linux/media.h>
#include <linux/videodev2.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <alsa/asoundlib.h>
#include <regoggles_version.h>

#define MEDIA_BIN   "/usr/bin/media-pipeline"
#define RTSP_PORT   8554
#define RTSP_PORT1  8555   /* per-camera processes need their own port */
#define WRTC_PORT   8090
#define WRTC_PORT1  8091   /* per-camera webrtc signaling */
#define RESPAWN_MS  1500       /* first retry after a death; doubles per consecutive one */
#define RESPAWN_MAX_MS 30000   /* ...and stops here: a camera that never comes up is
                               * retried at this rate, never given up */
#define RESPAWN_HEALTHY_S 60   /* a process that lived this long streamed (its own
                               * watchdog kills a frameless one after 5 s): its death
                               * is a one-off, so the next retry is the first one */
#define REC_START_RETRIES 2   /* fresh process when a record dies before its first frame:
                               * a camera-2 start right after its slot was powered again
                               * needed three processes on the bench (12-04) */
#define REC_START_RETRY_S 35  /* ... only this long after the record start */
#define REC_FIRST_FRAME_S 12  /* no encoded frame this long after a record spawn: wedged */
#define DEF_NAME    "ch0"

struct cam {
	int bus;                   /* TWI the sensor answers on */
	const char *drv;           /* i2c driver that binds it */
};

static const struct cam cams[2] = {
	{ 1, "sc1220iot_mipi" },   /* cam0: built-in, TWI1 */
	{ 3, "sc1220iot_mipi_2" }, /* cam2: external module via PY32, TWI3 */
};

static struct ubus_context *ctx;
static struct blob_buf b;
static struct blob_buf evt_b;

/* ── session state ─────────────────────────────────────────────── */

/* per-camera session slot; one media process per ACTIVE camera —
 * starting or stopping one never touches the other (owner's continuity
 * rule; the shared-process model restarted the sibling every change) */
struct cam_sess {
	int active;
	int w, h, fps, br;         /* br: what the encoder runs now */
	int br_req;                /* what the caller asked for */
	int cap_h, clamped;        /* the dual-stream height cap in force */
	int sink_rtsp, sink_webrtc;
	char name[17];
	char pass[33];             /* RTSP digest; cam0's governs its server */
	char url[64];
};

static struct cam_sess CS[2];
static int session_id;        /* bumps on every spawn */

struct media_slot {
	pid_t pid;
	struct uloop_process up;
	int want_running;
	int failures;          /* consecutive deaths without a healthy run */
	time_t t_spawn;
	long t_retry_ms;       /* monotonic ms: the earliest respawn after a death */
	int paused_mask;       /* cams whose sinks this process holds off */
};
static struct media_slot MP[2];

/* ── recording session (C5) ─────────────────────────────────────
 * One session per record.start; it OWNS the media process while it
 * lasts (the pipeline takes -r/-R at spawn, so a record.start on a
 * running stream restarts the process with the record flags — the
 * stream blips for ~1s, the sibling cam stays configured). When every
 * session cam already streams, the running process opens its recorders
 * in place instead (no blip).
 * The caller owns the session dir (/mnt/UDISK/recordings/<id>, created
 * by regogglesd's capture orchestrator): media-pipeline writes
 * cam<N>-<seg>.mp4 + cam<N>-<epoch>.timing there, plus the session's
 * audio mode — "mp4": an AAC track inside every MP4, "wav": audio.wav
 * + audio.timing beside them (all from media-pipeline's 4-slot
 * capture). How long the session lasts is the caller's business. */
#define REC_ROOT "/mnt/UDISK/recordings"
#define REC_ROOT_LEN (sizeof(REC_ROOT))
#define REC_RESERVE_MB 64
enum { REC_AUDIO_NONE = 0, REC_AUDIO_MP4 = 1, REC_AUDIO_WAV = 2 };
static const char *const rec_audio_name[] = { "", "mp4", "wav" };
struct rec_sess {
	int active;
	char id[36];              /* the session dir's name */
	char dir[96];
	int seg_s;
	int audio;                /* REC_AUDIO_* */
	int mics;                /* codec "Mic Mask": bit0 left, 1 right, 2 middle */
	int gain;                /* record gain in dB */
	int cams;                /* bitmask: bit0 cam0, bit1 cam1 */
	int streams_before;      /* cams that were streaming: resumed on stop */
	int runtime;             /* recorders opened in the running process */
	int sent[2];             /* runtime: per process, recorders opened there */
	time_t t_start;
	pid_t pid;
	int start_retries;       /* bring-up retries used so far */
};
static struct rec_sess REC;

/* video bytes on disk for this record: the "first frame arrived" test */
static int rec_has_video(void)
{
	char path[160];
	struct stat st;
	struct dirent *e;
	DIR *d = opendir(REC.dir);
	if (!d)
		return 0;
	int got = 0;
	while (!got && (e = readdir(d))) {
		if (strncmp(e->d_name, "cam", 3) || !isdigit((unsigned char)e->d_name[3]))
			continue;
		if (!strstr(e->d_name, ".mp4"))
			continue;   /* the sealed file or its .mp4.part */
		snprintf(path, sizeof(path), "%s/%s", REC.dir, e->d_name);
		if (stat(path, &st) == 0 && st.st_size > 0)
			got = 1;
	}
	closedir(d);
	return got;
}
static void rec_resume_streams(void);
static void rec_stop(const char *reason);
static void rec_publish(const char *evt, const char *file, long long bytes,
			const char *reason);
static void state_publish(void);
static int photo_shot_exec(int cam, int w, int h, int quality,
			   const char *out);
static void media_publish_reason(const char *evt, int cam, const char *reason);

static void media_publish(const char *evt, int cam)
{
	media_publish_reason(evt, cam, NULL);
}

/* reason: why a stream ended when the caller ended it (module power loss) */
static void media_publish_reason(const char *evt, int cam, const char *reason)
{
	blob_buf_init(&evt_b, 0);
	blobmsg_add_u32(&evt_b, "cam", cam);
	blobmsg_add_u32(&evt_b, "pid", cam >= 0 ? MP[cam].pid : -1);
	blobmsg_add_u32(&evt_b, "session_id", session_id);
	if (reason)
		blobmsg_add_string(&evt_b, "reason", reason);
	ubus_send_event(ctx, evt, evt_b.head);
	state_publish();
}

static int media_spawn(int cam);
static void media_spawn_to(struct uloop_timeout *t);
static void rec_watch_cb(struct uloop_timeout *t);
static void media_kill(int cam);
static int start_one(struct blob_attr *tb[], int i);

/* ── recording helpers ─────────────────────────────────────────── */

static void rec_audio_add(struct blob_buf *buf);

/* reason on a stop: who ended it — "user" or "thermal" */
static void rec_publish(const char *evt, const char *file, long long bytes,
			const char *reason)
{
	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "record_id", REC.id);
	blobmsg_add_string(&evt_b, "dir", REC.dir);
	blobmsg_add_u32(&evt_b, "cams", REC.cams);
	blobmsg_add_string(&evt_b, "audio", rec_audio_name[REC.audio]);
	if (REC.audio)
		rec_audio_add(&evt_b);
	if (reason)
		blobmsg_add_string(&evt_b, "reason", reason);
	if (file)
		blobmsg_add_string(&evt_b, "file", file);
	if (bytes >= 0)
		blobmsg_add_u64(&evt_b, "bytes", bytes);
	ubus_send_event(ctx, evt, evt_b.head);
	state_publish();
}

/* Runtime record control of a running media process (see media-pipeline's
 * rec_ctrl_thread): no restart, the streams and the preview stay up.
 * → 0 with the reply, -1 on I/O error, -2 when nobody answered. */
#define REC_CTRL "/tmp/rg_rec_ctrl"
#define REC_ACK "/tmp/rg_rec_ack"
static int rec_runtime_cmd(const char *line, char *reply, size_t rlen,
			   int timeout_ms)
{
	char tmp[96];
	unlink(REC_ACK);
	snprintf(tmp, sizeof(tmp), "%s.tmp", REC_CTRL);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return -1;
	fprintf(f, "%s\n", line);
	fclose(f);
	if (rename(tmp, REC_CTRL) != 0) {
		unlink(tmp);
		return -1;
	}
	reply[0] = 0;
	for (int i = 0; i < timeout_ms / 50; i++) {
		FILE *a = fopen(REC_ACK, "r");
		if (a) {
			int got = fgets(reply, rlen, a) != NULL;
			fclose(a);
			unlink(REC_ACK);
			return got && reply[0] ? 0 : -1;
		}
		usleep(50 * 1000);
	}
	return -2;
}

static int rec_valid_id(const char *n)
{
	size_t len = strnlen(n, 33);

	if (len < 1 || len > 32)
		return 0;
	for (const char *p = n; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-')
			return 0;
	return 1;
}

/* orphans of a previous camerad still hold VI/VENC and the files */
static void media_kill_strays(void)
{
	DIR *d;
	struct dirent *e;

	for (int round = 0; round < 60; round++) {
		int alive = 0;
		d = opendir("/proc");
		if (!d)
			return;
		while ((e = readdir(d))) {
			if (e->d_name[0] < '0' || e->d_name[0] > '9')
				continue;
			char link[64], tgt[128];
			snprintf(link, sizeof(link), "/proc/%s/exe", e->d_name);
			ssize_t len = readlink(link, tgt, sizeof(tgt) - 1);
			if (len <= 0)
				continue;
			tgt[len] = '\0';
			if (strcmp(tgt, MEDIA_BIN))
				continue;
			kill(atoi(e->d_name), round < 50 ? SIGTERM : SIGKILL);
			alive = 1;
		}
		closedir(d);
		if (!alive)
			return;
		usleep(100 * 1000);
	}
}

static long long rec_free_mb(void)
{
	char buf[256];
	FILE *f = popen("df -m /mnt/UDISK 2>/dev/null | tail -1", "r");
	if (!f)
		return -1;
	long long mb = -1;
	if (fgets(buf, 4, f)) {}
	if (fgets(buf, sizeof(buf), f)) {
		char *p = buf;
		int col = 0;
		while (*p && col < 3) { while (*p == ' ') p++; while (*p && *p != ' ') p++; col++; }
		while (*p == ' ') p++;
		mb = atoll(p);
	}
	pclose(f);
	return mb;
}

/* ── thermal policy (sysd publishes sys.thermal) ─────────────────
 * Level 1 caps every encoder in place (B: no restart, the recording
 * carries on); level 2 stops the streams — a process that is recording
 * only loses its sinks (P), any other is killed — and refuses new ones;
 * level 3 also ends the recording and refuses capture. The policy never
 * restarts a process: when the level drops, held-off sinks come back in
 * the same process (Q) and the encoders go back to what was asked. */
static int thermal_level;       /* 0 until sysd answered */
static int thermal_cap;         /* bps, 0 = no cap */
static unsigned br_dirty;       /* cams whose bitrate has not reached the encoder */
static const char *const thermal_name[] = { "ok", "limited", "no_stream", "no_capture" };

/* the process serving a camera: cam0 rides in cam1's dual process */
static int proc_of(int cam)
{
	if (cam == 0)
		return MP[0].pid > 0 ? 0 : (MP[1].pid > 0 ? 1 : -1);
	return MP[1].pid > 0 ? 1 : -1;
}

/* the cameras a process captures: the dual process always has ch0 */
static int proc_mask(int p)
{
	return p == 1 ? 3 : 1;
}

static int rec_in_process(int p)
{
	if (!REC.active)
		return 0;
	return REC.runtime ? REC.sent[p] : (p == 1 || (REC.cams & (1 << p)));
}

static int br_eff(int req)
{
	return thermal_level >= 1 && thermal_cap > 0 && req > thermal_cap ?
	       thermal_cap : req;
}

/* "P" / "Q <pid> <mask>" to one process; 0 when it acknowledged */
static int sinks_cmd(char op, int p, int mask)
{
	char line[64], reply[64];

	for (int try = 0; try < 2; try++) {
		snprintf(line, sizeof(line), "%c %d %d", op, (int)MP[p].pid, mask);
		if (rec_runtime_cmd(line, reply, sizeof(reply), 500) == 0 &&
		    reply[0] == op)
			return 0;
	}
	return -1;
}

/* one value per command: the cams whose bitrate changed */
static void thermal_flush_br(void)
{
	char line[64], reply[24];

	for (int i = 0; i < 2; i++) {
		int p = proc_of(i);

		if (!(br_dirty & (1 << i)) || !CS[i].active || p < 0)
			continue;
		snprintf(line, sizeof(line), "B %d %d %d", (int)MP[p].pid,
			 1 << i, CS[i].br);
		if (rec_runtime_cmd(line, reply, sizeof(reply), 1000) == 0 &&
		    reply[0] == 'B')
			br_dirty &= ~(1 << i);
		else
			fprintf(stderr, "camerad: thermal: cam%d still at its old bitrate (no answer)\n",
				i);
	}
}

/* the cams of process p that no stream uses: sinks off, the process
 * carries on (it is recording) */
static void hold_sinks(int p)
{
	int mask = proc_mask(p) & ~MP[p].paused_mask;

	for (int i = 0; i < 2; i++)
		if (CS[i].active)
			mask &= ~(1 << i);
	if (mask && sinks_cmd('P', p, mask) == 0)
		MP[p].paused_mask |= mask;
}

/* level 2: a recording process keeps running with its sinks off, any
 * other process is killed. Idempotent: also retries a P nobody took. */
static void thermal_streams_off(void)
{
	for (int p = 0; p < 2; p++) {
		int mask = proc_mask(p) & ~MP[p].paused_mask;

		if (MP[p].pid <= 0 || !mask)
			continue;
		if (!rec_in_process(p)) {
			media_kill(p);
			continue;
		}
		if (sinks_cmd('P', p, mask) == 0)
			MP[p].paused_mask |= mask;
		else
			fprintf(stderr, "camerad: thermal: process %d did not take P, its sinks are still on\n",
				(int)MP[p].pid);
	}
	state_publish();
}

/* below level 2 again: the sinks the policy holds off come back for
 * every camera whose stream is still up — same process, same session */
static void thermal_sinks_on(void)
{
	for (int p = 0; p < 2; p++) {
		int mask = 0;

		for (int i = 0; i < 2; i++)
			if ((MP[p].paused_mask >> i & 1) && CS[i].active)
				mask |= 1 << i;
		if (MP[p].pid <= 0 || !mask)
			continue;
		if (sinks_cmd('Q', p, mask) == 0)
			MP[p].paused_mask &= ~mask;
		else
			fprintf(stderr, "camerad: thermal: process %d did not take Q, its sinks stay off\n",
				(int)MP[p].pid);
	}
}

static struct uloop_timeout media_respawn_to = { .cb = media_spawn_to };
static struct uloop_timeout rec_watch_to = { .cb = rec_watch_cb };

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* RESPAWN_MS, doubling per consecutive death, capped at RESPAWN_MAX_MS */
static int respawn_delay_ms(int failures)
{
	int ms = RESPAWN_MS;

	for (int i = 1; i < failures && ms < RESPAWN_MAX_MS; i++)
		ms <<= 1;
	return ms > RESPAWN_MAX_MS ? RESPAWN_MAX_MS : ms;
}

/* one timer for both cameras: it fires at the earliest t_retry_ms among the
 * slots that want a process and have none */
static void media_respawn_arm(void)
{
	long now = now_ms();
	long next = 0;

	uloop_timeout_cancel(&media_respawn_to);
	for (int i = 0; i < 2; i++) {
		if (!MP[i].want_running || MP[i].pid >= 0)
			continue;
		if (!next || MP[i].t_retry_ms < next)
			next = MP[i].t_retry_ms;
	}
	if (next)
		uloop_timeout_set(&media_respawn_to, next > now ? next - now : 1);
}

/* The record's pipeline is gone — it exited, or the frame watchdog killed
 * it. A process dying under a record session ends that session first
 * (truncated files): what is respawned afterwards is the stream, never the
 * recording. Returns 1 when a fresh process was started for the record. */
static int record_pipeline_gone(int cam, int ret)
{
	if (!REC.active || !((REC.cams >> cam) & 1))
		return 0;
	int others = 0;
	for (int i = 0; i < 2; i++)
		if ((REC.cams & (1 << i)) && MP[i].pid > 0)
			others = 1;
	if (!others && REC.start_retries < REC_START_RETRIES &&
	    time(NULL) - REC.t_start <= REC_START_RETRY_S && !rec_has_video()) {
		/* bring-up retry: camera-2's I2C start fails ~1 in 7 (TWI stuck
		 * at stream-on) and the pipeline then exits at init, wedges in
		 * it, or runs frameless until its own watchdog; a fresh process
		 * after the full teardown comes up clean */
		REC.start_retries++;
		fprintf(stderr, "camerad: record %s: pipeline gone before its first "
			"frame (ret=%d), starting a fresh one (%d/%d)\n",
			REC.id, ret, REC.start_retries, REC_START_RETRIES);
		MP[cam].want_running = 1;
		MP[cam].failures = 0;
		MP[cam].t_retry_ms = now_ms() + RESPAWN_MS;
		media_respawn_arm();
		return 1;
	}
	if (others)
		return 0;
	for (int i = 0; i < 2; i++) {
		if (!(REC.cams & (1 << i)) || (REC.streams_before & (1 << i)))
			continue;
		MP[i].want_running = 0;    /* the session owned this stream */
		CS[i].active = 0;
	}
	REC.runtime = 0;
	REC.sent[0] = REC.sent[1] = 0;
	REC.active = 0;
	uloop_timeout_cancel(&rec_watch_to);
	fprintf(stderr, "camerad: record error %s (pipeline died, ret=%d)\n",
		REC.id, ret);
	rec_publish("camera.record.error", NULL, -1, NULL);
	return 0;
}

static void media_exit_cb(struct uloop_process *p, int ret)
{
	int cam = -1;
	for (int i = 0; i < 2; i++)
		if (&MP[i].up == p)
			cam = i;
	if (cam < 0)
		return;
	time_t now = time(NULL);

	if (WIFSIGNALED(ret) && WTERMSIG(ret) != SIGTERM && WTERMSIG(ret) != SIGKILL) {
		/* the kernel log of the moment does not survive the reboot */
		char cmd[160];
		snprintf(cmd, sizeof cmd,
			 "/usr/sbin/regoggles-crashlog media-pipeline 'cam%d signal %d' "
			 "/mnt/UDISK/media-pipeline.log dmesg >/dev/null 2>&1",
			 cam, WTERMSIG(ret));
		system(cmd);
	}

	MP[cam].pid = -1;
	if (record_pipeline_gone(cam, ret))
		return;                 /* a fresh process for the record keeps the held bits */
	MP[cam].paused_mask = 0;
	if (MP[cam].want_running) {
		if (thermal_level >= 2) {
			/* nothing streams at this level: let it stay down */
			MP[cam].want_running = 0;
			CS[cam].active = 0;
		} else {
			/* a process that dies before RESPAWN_HEALTHY_S never streamed
			 * (its own watchdog exits a frameless one after 5 s): each such
			 * death in a row waits longer before the next start, so a camera
			 * that never comes up is re-armed rarely instead of endlessly.
			 * A death after a long run is a one-off: retried at once. */
			if (now - MP[cam].t_spawn >= RESPAWN_HEALTHY_S)
				MP[cam].failures = 0;
			if (MP[cam].failures < 8)
				MP[cam].failures++;
			int delay = respawn_delay_ms(MP[cam].failures);

			MP[cam].t_retry_ms = now_ms() + delay;
			fprintf(stderr, "camerad: cam%d died (ret=%d, lived %lds): "
				"retry %d in %.1f s\n",
				cam, ret, (long)(now - MP[cam].t_spawn),
				MP[cam].failures, delay / 1000.0);
			media_respawn_arm();
			return;
		}
	}
	media_publish("camera.stream.down", cam);
}

static void media_spawn_to(struct uloop_timeout *t)
{
	long now = now_ms();

	(void)t;
	for (int i = 0; i < 2; i++) {
		if (!MP[i].want_running || MP[i].pid >= 0 || MP[i].t_retry_ms > now)
			continue;
		if (media_spawn(i) != 0)
			MP[i].t_retry_ms = now + RESPAWN_MAX_MS;   /* no busy loop on a failed fork */
	}
	media_respawn_arm();
}

#define MAX_CAM_MODES 8
struct cam_mode {
	int w, h, fps;
};
static struct cam_mode cam_modes[2][MAX_CAM_MODES];
static int cam_nmodes[2];

/* Enumerate discrete modes from the kernel V4L2 video node (/dev/video0|1).
 * Cached per camera while present; cleared on module loss so a swapped sensor
 * is re-read. */
static int cam_modes_load(int cam)
{
	char dev[24];
	int fd, n = 0;

	if (cam < 0 || cam > 1)
		return 0;
	if (cam_nmodes[cam] > 0)
		return cam_nmodes[cam];
	snprintf(dev, sizeof(dev), "/dev/video%d", cam);
	fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 0;
	int inp = 0;
	ioctl(fd, VIDIOC_S_INPUT, &inp);
	struct v4l2_fmtdesc fm = { .index = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
	if (ioctl(fd, VIDIOC_ENUM_FMT, &fm) < 0) {
		close(fd);
		return 0;
	}
	for (int idx = 0; idx < MAX_CAM_MODES; idx++) {
		struct v4l2_frmsizeenum fs = { .index = (uint32_t)idx, .pixel_format = fm.pixelformat };
		if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) < 0)
			break;
		if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE)
			continue;
		int fps = 30;
		struct v4l2_frmivalenum fi = {
			.index = 0, .pixel_format = fm.pixelformat,
			.width = fs.discrete.width, .height = fs.discrete.height,
		};
		if (ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fi) == 0 &&
		    fi.type == V4L2_FRMIVAL_TYPE_DISCRETE && fi.discrete.numerator > 0)
			fps = (int)(fi.discrete.denominator / fi.discrete.numerator);
		cam_modes[cam][n].w = (int)fs.discrete.width;
		cam_modes[cam][n].h = (int)fs.discrete.height;
		cam_modes[cam][n].fps = fps > 0 ? fps : 30;
		n++;
	}
	close(fd);
	cam_nmodes[cam] = n;
	return n;
}

/* Toggle a media link by entity names on /dev/media0. Needed when camera-1
 * registers late (higher entity id than boot-registered ToF on shared mipi.1):
 * libisp walks enabled links in entity-id order, so disabling vl53l9->mipi.1
 * while cam1 runs guarantees ISP1 binds to sc1220iot_mipi_2. */
static void media_link_set(const char *src_name, const char *dst_name, int enable)
{
	int fd = open("/dev/media0", O_RDWR);
	if (fd < 0)
		return;
	__u32 src_id = 0, dst_id = 0, id = 0;
	for (;;) {
		struct media_entity_desc ed = { .id = id | MEDIA_ENT_ID_FLAG_NEXT };
		if (ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &ed) < 0)
			break;
		id = ed.id;
		if (!strcmp(ed.name, src_name))
			src_id = ed.id;
		else if (!strcmp(ed.name, dst_name))
			dst_id = ed.id;
	}
	if (src_id && dst_id) {
		struct media_link_desc ld;
		memset(&ld, 0, sizeof(ld));
		ld.source.entity = src_id;
		ld.source.index = 0;
		ld.source.flags = MEDIA_PAD_FL_SOURCE;
		ld.sink.entity = dst_id;
		ld.sink.index = 0;
		ld.sink.flags = MEDIA_PAD_FL_SINK;
		ld.flags = enable ? MEDIA_LNK_FL_ENABLED : 0;
		ioctl(fd, MEDIA_IOC_SETUP_LINK, &ld);
	}
	close(fd);
}

static char slot_argv[2][5][16];   /* per-cam string storage across fork */

static int media_spawn(int cam)
{
	char port[8];
	char *argv[64];             /* dual + both WebRTC sinks + record options */
	int ai = 0;
	struct cam_sess *cs = &CS[cam];
	struct media_slot *m = &MP[cam];

	if (m->pid > 0 || !cs->active)
		return 0;
	snprintf(slot_argv[cam][0], 16, "%d", cam);
	snprintf(slot_argv[cam][1], 16, "%d", cs->w);
	snprintf(slot_argv[cam][2], 16, "%d", cs->h);
	snprintf(slot_argv[cam][3], 16, "%d", cs->fps);
	snprintf(slot_argv[cam][4], 16, "%d", cs->br);
	if (cam == 1) {
		media_link_set("vl53l9_mipi", "sunxi_mipi.1", 0);
		media_link_set("sc1220iot_mipi_2", "sunxi_mipi.1", 1);
		/* ch0 rides in the dual process: configured ch0 brings its values,
		 * an idle ch0 takes the smallest kernel mode capped at 15 fps */
		const struct cam_sess *c0 = CS[0].active ? &CS[0] : NULL;
		int n0 = cam_modes_load(0);
		const struct cam_mode *m0 = n0 > 0 ? &cam_modes[0][n0 - 1] : NULL;
		int iw = m0 ? m0->w : cs->w;
		int ih = m0 ? m0->h : cs->h;
		int ifps = m0 ? (m0->fps > 15 ? 15 : m0->fps) : 15;
		snprintf(slot_argv[0][1], 16, "%d", c0 ? c0->w : iw);
		snprintf(slot_argv[0][2], 16, "%d", c0 ? c0->h : ih);
		snprintf(slot_argv[0][3], 16, "%d", c0 ? c0->fps : ifps);
		snprintf(slot_argv[0][4], 16, "%d", c0 ? c0->br : 2000000);
	}
	snprintf(port, sizeof(port), "%d", cam ? RTSP_PORT1 : RTSP_PORT);

	if (cam == 1) {
		/* cam1 needs ch0 online to init CSI (vcuenc_irq_flag=0
		 * without it) — dual, BOTH online (board-proven 2026-11-23:
		 * 2x 30fps @2000x1488, clean exit via one-destroy teardown) */
		argv[ai++] = MEDIA_BIN;
		argv[ai++] = "-n"; argv[ai++] = "2";
		argv[ai++] = "-O"; argv[ai++] = "1";
		argv[ai++] = "-W0"; argv[ai++] = slot_argv[0][1];
		argv[ai++] = "-H0"; argv[ai++] = slot_argv[0][2];
		argv[ai++] = "-f0"; argv[ai++] = slot_argv[0][3];
		argv[ai++] = "-b0"; argv[ai++] = slot_argv[0][4];
		argv[ai++] = "-W1"; argv[ai++] = slot_argv[1][1];
		argv[ai++] = "-H1"; argv[ai++] = slot_argv[1][2];
		argv[ai++] = "-f1"; argv[ai++] = slot_argv[1][3];
		argv[ai++] = "-b1"; argv[ai++] = slot_argv[1][4];
	} else {
		argv[ai++] = MEDIA_BIN;
		argv[ai++] = "-S"; argv[ai++] = slot_argv[cam][0];
		argv[ai++] = "-W0"; argv[ai++] = slot_argv[cam][1];
		argv[ai++] = "-H0"; argv[ai++] = slot_argv[cam][2];
		argv[ai++] = "-f0"; argv[ai++] = slot_argv[cam][3];
		argv[ai++] = "-b0"; argv[ai++] = slot_argv[cam][4];
	}
	argv[ai++] = "-p"; argv[ai++] = port;
	if (cam == 1) {
		argv[ai++] = "-N"; argv[ai++] = DEF_NAME;
		argv[ai++] = "-M";
		/* the dual names ch0 "ch0": a same-named ch1 stream replaces it */
		argv[ai++] = cs->name[0] && strcmp(cs->name, DEF_NAME) ? cs->name : "ch1";
		argv[ai++] = "-A"; argv[ai++] = "";
	} else {
		argv[ai++] = "-N";
		argv[ai++] = cs->name[0] ? cs->name : DEF_NAME;
		argv[ai++] = "-A";
		argv[ai++] = cs->pass[0] ? cs->pass : "";
	}
	static char w0[8], w1[8];
	int want_w0 = (cam == 0 && cs->sink_webrtc) ||
		      (cam == 1 && CS[0].active && CS[0].sink_webrtc);
	int want_w1 = (cam == 1 && cs->sink_webrtc);
	if (want_w0) {
		snprintf(w0, 8, "%d", WRTC_PORT);
		argv[ai++] = "-w0"; argv[ai++] = w0;
	}
	if (want_w1) {
		snprintf(w1, 8, "%d", WRTC_PORT1);
		argv[ai++] = "-w1"; argv[ai++] = w1;
	}
	/* record sink: the dual process carries both cams' files; a solo
	 * process records only when its cam is in the session */
	if (REC.active && (cam == 1 || (REC.cams & (1 << cam)))) {
		static char rdir[96], rseg[8], rmask[8];
		snprintf(rdir, sizeof(rdir), "%s", REC.dir);
		snprintf(rseg, sizeof(rseg), "%d", REC.seg_s);
		snprintf(rmask, sizeof(rmask), "%d", REC.cams);
		argv[ai++] = "-r"; argv[ai++] = rdir;
		argv[ai++] = "-R"; argv[ai++] = rseg;
		argv[ai++] = "-I"; argv[ai++] = rmask;
		if (REC.audio == REC_AUDIO_MP4)
			argv[ai++] = "-E", argv[ai++] = "1";
		else if (REC.audio == REC_AUDIO_WAV)
			argv[ai++] = "-Q", argv[ai++] = "1";
		if (REC.audio) {
			static char rmics[8], rgain[8];

			snprintf(rmics, sizeof(rmics), "%d", REC.mics);
			snprintf(rgain, sizeof(rgain), "%d", REC.gain);
			argv[ai++] = "-m"; argv[ai++] = rmics;
			argv[ai++] = "-g"; argv[ai++] = rgain;
		}
	}
	/* born with its sinks off: the policy holds them, or this process
	 * replaces one whose sinks it held */
	int zmask = thermal_level >= 2 ? proc_mask(cam) : m->paused_mask;
	if (zmask) {
		static char z[8];

		snprintf(z, sizeof(z), "%d", zmask);
		argv[ai++] = "-z";
		argv[ai++] = z;
	}
	argv[ai] = NULL;

	memset(&m->up, 0, sizeof(m->up));
	m->up.pid = fork();
	if (m->up.pid < 0)
		return -1;
	if (m->up.pid == 0) {
		/* the pipeline's stdout/stderr carry its per-10s venc stats
		 * and the recorder/seal log — keep them on UDISK (tmpfs is 8 MB) */
		int lf = open("/mnt/UDISK/media-pipeline.log",
			      O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (lf >= 0) {
			/* starts over past 512 KB */
			struct stat lst;
			if (fstat(lf, &lst) == 0 && lst.st_size > 512 * 1024)
				ftruncate(lf, 0);
			dup2(lf, STDOUT_FILENO);
			dup2(lf, STDERR_FILENO);
			if (lf > 2)
				close(lf);
		}
		execv(MEDIA_BIN, argv);
		_exit(127);
	}
	m->up.cb = media_exit_cb;
	uloop_process_add(&m->up);
	m->paused_mask = zmask;     /* the argv carried the capped bitrate */
	br_dirty &= ~proc_mask(cam);
	session_id++;
	snprintf(cs->url, sizeof(cs->url), "rtsp://<device>:%d/%s",
		 cam ? RTSP_PORT1 : RTSP_PORT,
		 cs->name[0] ? cs->name : (cam ? "ch1" : DEF_NAME));
	fprintf(stderr, "camerad: cam%d pid %d (%dx%d@%d)\n",
		cam, m->up.pid, cs->w, cs->h, cs->fps);
	m->pid = m->up.pid;
	m->t_spawn = time(NULL);
	if (REC.active && !REC.runtime && (cam == 1 || (REC.cams & (1 << cam)))) {
		REC.pid = m->up.pid;
		uloop_timeout_set(&rec_watch_to, REC_FIRST_FRAME_S * 1000);
	}
	media_publish("camera.stream.up", cam);
	return 0;
}

/* SIGTERM, the time a recording process needs to seal its files, SIGKILL */
static void media_reap(pid_t pid, int recording)
{
	kill(pid, SIGTERM);   /* media-pipeline shuts down cleanly on it */
	/* a recording process seals its muxers (StopChn = flush + moov per
	 * camera) before the pipeline teardown — 2 s was SIGKILLed mid-seal
	 * and left 0-byte .mp4 files (bench 2026-11-23); give it 10 s */
	int grace = recording ? 100 : 20;
	for (int i = 0; i < grace; i++) {
		usleep(100 * 1000);
		if (waitpid(pid, NULL, WNOHANG) == pid)
			return;
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
}

static void media_kill(int cam)
{
	struct media_slot *m = &MP[cam];
	if (m->pid <= 0)
		return;
	m->want_running = 0;
	m->paused_mask = 0;
	/* drop the watcher BEFORE reaping: we are inside a method handler
	 * and a lingering watcher would fire against a reaped pid */
	uloop_process_delete(&m->up);
	pid_t pid = m->pid;
	int recording = REC.active;
	m->pid = -1;
	media_reap(pid, recording);
}

/* ── presence (same law as sysd: binding OR chip-ID) ───────────── */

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

/* ── readout orientation: the sensor driver's flip0/flip1 knobs (register
 * 0x3221 none/mirror/flip/both, applied by the driver at the next stream-on
 * of that camera; bit0 = mirror, bit1 = flip). The FAE table's 0x66 (driver
 * value 3) is the normal mounting, so the API's hflip/vflip are RELATIVE to
 * it: driver = 3 ^ (hflip | vflip << 1). Kept in /etc/regoggles/camera-flip
 * (driver values) so the setting survives a reboot (restored at start).
 * The mounting itself is the device tree's (the driver turns the readout
 * of a module that sits rotated), so on both cameras "no flip" is an
 * upright picture; flipN_base is the driver value that corresponds to. */
#define FLIP_PARAM "/sys/module/sc1220iot_mipi/parameters/flip%d"
#define FLIP_BASE_PARAM "/sys/module/sc1220iot_mipi/parameters/flip%d_base"
#define FLIP_FILE "/etc/regoggles/camera-flip"
#define FLIP_NORMAL 3

static int flip_read(int cam)
{
	char p[96];
	FILE *f;
	int v = -1;

	snprintf(p, sizeof(p), FLIP_PARAM, cam);
	f = fopen(p, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%d", &v) != 1)
		v = -1;
	fclose(f);
	return (v >= 0 && v <= 3) ? v : -1;
}

/* the driver value behind "no flip": the mounting, 3 without the knob */
static int flip_baseline(int cam)
{
	char p[96];
	FILE *f;
	int v = -1;

	snprintf(p, sizeof(p), FLIP_BASE_PARAM, cam);
	f = fopen(p, "r");
	if (f) {
		if (fscanf(f, "%d", &v) != 1)
			v = -1;
		fclose(f);
	}
	return (v >= 0 && v <= 3) ? v : FLIP_NORMAL;
}

static int flip_write(int cam, int v)
{
	char p[96];
	FILE *f;

	snprintf(p, sizeof(p), FLIP_PARAM, cam);
	f = fopen(p, "w");
	if (!f)
		return -1;
	fprintf(f, "%d\n", v);
	fclose(f);
	return 0;
}

static void flip_save(int cam, int v)
{
	int cur[2] = { flip_read(0), flip_read(1) };
	FILE *f;

	cur[cam] = v;
	f = fopen(FLIP_FILE, "w");
	if (f) {
		fprintf(f, "%d %d\n", cur[0] < 0 ? flip_baseline(0) : cur[0],
			cur[1] < 0 ? flip_baseline(1) : cur[1]);
		fclose(f);
	}
}

static void flip_restore(void)
{
	int a = -1, b = -1;
	FILE *f = fopen(FLIP_FILE, "r");

	if (f) {
		if (fscanf(f, "%d %d", &a, &b) != 2)
			a = b = -1;
		fclose(f);
	}
	flip_write(0, a >= 0 && a <= 3 ? a : flip_baseline(0));
	flip_write(1, b >= 0 && b <= 3 ? b : flip_baseline(1));
}

/* hflip / vflip relative to the normal mounting */
static void add_flip(int cam)
{
	int v = flip_read(cam);

	if (v < 0)
		v = flip_baseline(cam);
	v ^= flip_baseline(cam);
	blobmsg_add_u8(&b, "hflip", v & 1);
	blobmsg_add_u8(&b, "vflip", (v >> 1) & 1);
}

/* ── extension slot 1: camera-2's module, powered by the WQ ────── */

/* The rail as sysd reports it (sys.module.1 events, read once at start).
 * While it is down camera-1 is absent whatever the i2c driver says: the
 * client stays bound across a power cut, and a start would only spend
 * media-pipeline's respawn ladder on a sensor that is off. The sensor
 * re-initialises at the next open after the rail is back (retry path). */
#define WQ_DRV_DIR "/sys/bus/serial/drivers/wq7036"
static int slot1_powered = 1;

/* 0 absent 1 present_off 2 present_on 3 gpio_fault, -1 = no answer */
static int slot1_status(void)
{
	DIR *d = opendir(WQ_DRV_DIR);
	struct dirent *ent;
	int st = -1;

	if (!d)
		return -1;
	while (st < 0 && (ent = readdir(d))) {
		char p[320];
		FILE *f;
		unsigned s1;

		if (ent->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s/modules", WQ_DRV_DIR, ent->d_name);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (fscanf(f, "count=%*u slot1=%u", &s1) == 1)
			st = (int)s1;
		fclose(f);
	}
	closedir(d);
	return st;
}

static int cam_present(int i)
{
	if (i == 1) {
		if (!slot1_powered || access("/dev/video1", F_OK) != 0)
			return 0;
	}
	return i2c_driver_bound(cams[i].drv) || sc1220_seated(cams[i].bus);
}

/* The module lost power (or was pulled): its sensor delivers nothing more,
 * so camera-1's stream ends here instead of freezing; a record that runs on
 * camera-1's process (with or without camera-0) ends with its files sealed
 * by the pipeline's SIGTERM; camera-0's stream, if it rode that process,
 * comes back on its own. Nothing respawns camera-1 until the rail is back. */
static void cam1_module_lost(const char *reason)
{
	pid_t pid = MP[1].pid;
	int riding = CS[0].active && MP[0].pid < 0 && pid > 0;
	/* a record with camera-1 in it, or one whose only process is cam 1's;
	 * also when that process is already dead with a bring-up retry pending,
	 * so the retry must not spawn a doomed pipeline behind this */
	int rec_hit = REC.active &&
		      (((REC.cams >> 1) & 1) || (pid > 0 && MP[0].pid < 0));

	/* the process is off the books, the events go out at once: the wait
	 * for it to seal and exit (up to 10 s with its camera gone) comes
	 * after, not before the user learns the record ended */
	MP[1].want_running = 0;
	MP[1].paused_mask = 0;
	cam_nmodes[1] = 0;
	if (pid > 0) {
		uloop_process_delete(&MP[1].up);
		MP[1].pid = -1;
	}
	if (CS[1].active || rec_hit) {
		CS[1].active = 0;
		media_publish_reason("camera.stream.down", 1, reason);
	}
	if (rec_hit) {
		REC.runtime = 0;
		REC.sent[0] = REC.sent[1] = 0;
		REC.active = 0;
		uloop_timeout_cancel(&rec_watch_to);
		fprintf(stderr, "camerad: record error %s (camera-1 module %s)\n",
			REC.id, reason);
		rec_publish("camera.record.error", NULL, -1, NULL);
	}
	if (pid > 0)
		media_reap(pid, rec_hit);
	if (riding) {
		MP[0].want_running = 1;
		MP[0].failures = 0;
		media_spawn(0);
	}
	fprintf(stderr, "camerad: camera-1 module %s\n", reason);
}

enum { ME_STATUS, __ME_MAX };
static const struct blobmsg_policy module_policy[] = {
	[ME_STATUS] = { .name = "status", .type = BLOBMSG_TYPE_STRING },
};

static void module_recv(struct ubus_context *c, struct ubus_event_handler *ev,
			const char *type, struct blob_attr *msg)
{
	struct blob_attr *tb[__ME_MAX];
	const char *st;

	blobmsg_parse(module_policy, __ME_MAX, tb, blob_data(msg), blob_len(msg));
	st = tb[ME_STATUS] ? blobmsg_get_string(tb[ME_STATUS]) : "";
	if (!strcmp(st, "present_on"))
		slot1_powered = 1;
	else if (slot1_powered) {
		slot1_powered = 0;
		cam1_module_lost(!strcmp(st, "absent") ? "module-removed" : "module-power-off");
	}
}

static struct ubus_event_handler module_ev;
static struct uloop_timeout slot1_to;

/* the rail's state once at start, so a module that is already off is known */
static void slot1_init(struct uloop_timeout *t)
{
	int st = slot1_status();

	if (st >= 0)
		slot1_powered = st == 2;
	fprintf(stderr, "camerad: extension slot 1 rail %s\n", slot1_powered ? "up" : "down");
}

/* ── ubus methods ──────────────────────────────────────────────── */

static int next_session_id;

static int camerad_list(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "cameras");
	for (int i = 0; i < 2; i++) {
		int pres = cam_present(i);
		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "id", i);
		blobmsg_add_string(&b, "name", i == 0 ? "builtin" : "external");
		blobmsg_add_u8(&b, "present", pres);
		blobmsg_add_u8(&b, "streaming", CS[i].active &&
			       (MP[i].pid > 0 || (i == 0 && MP[1].pid > 0)));
		add_flip(i);
		if (pres) {
			int n = cam_modes_load(i);
			void *ma = blobmsg_open_array(&b, "modes");
			for (int k = 0; k < n; k++) {
				void *mt = blobmsg_open_table(&b, NULL);
				blobmsg_add_u32(&b, "w", cam_modes[i][k].w);
				blobmsg_add_u32(&b, "h", cam_modes[i][k].h);
				blobmsg_add_u32(&b, "fps", cam_modes[i][k].fps);
				blobmsg_close_table(&b, mt);
			}
			blobmsg_close_array(&b, ma);
		} else {
			cam_nmodes[i] = 0;
		}
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* one status body for the camera.status reply AND the camera.state event:
 * the event carries the FULL post-transition state so pages never poll
 * (docs/api/conventions.md 状态复制). Fills the global b. */
/* media-pipeline's encoded-frame counters (it rewrites the file once a
 * second): "pictures flowing", as opposed to the process merely being up */
static unsigned long media_frames(int pid, int cam)
{
	char path[96], buf[64];
	unsigned long f[2] = { 0, 0 };
	FILE *fp;
	int n;

	snprintf(path, sizeof(path), "/tmp/rg_media_frames.%d", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	n = fscanf(fp, "%lu %lu", &f[0], &f[1]);
	fclose(fp);
	return n > cam ? f[cam] : 0;
}

/* Record-start frame watchdog: a pipeline that encoded nothing
 * REC_FIRST_FRAME_S after the record's spawn is wedged in its init (libmpi
 * waits forever on a VI that never answers) and would keep the session
 * "recording" for good. Kill it: record_pipeline_gone() then starts a fresh
 * process once, or fails the record. */
static void rec_watch_cb(struct uloop_timeout *t)
{
	(void)t;
	if (!REC.active || REC.runtime)
		return;
	unsigned long frames = 0;
	for (int i = 0; i < 2; i++)
		if (REC.cams & (1 << i))
			frames += media_frames(REC.pid, i);
	if (frames || rec_has_video())
		return;
	fprintf(stderr, "camerad: record %s: no frame %d s after start, killing the pipeline\n",
		REC.id, REC_FIRST_FRAME_S);
	int cam = -1;
	for (int i = 0; i < 2; i++)
		if (MP[i].pid > 0 && ((REC.cams & (1 << i)) || i == 1))
			cam = i;
	/* nothing was encoded, so no sealing grace: the short kill */
	int was = REC.active;
	REC.active = 0;
	for (int i = 0; i < 2; i++)
		if (MP[i].pid > 0 && ((REC.cams & (1 << i)) || i == 1))
			media_kill(i);
	REC.active = was;
	if (cam >= 0)
		record_pipeline_gone(cam, -1);
}

static int cam_led_auto = 1;
static int cam_photo_busy;

static void status_fill(void)
{
	int any = 0;
	for (int i = 0; i < 2; i++)
		any += (CS[i].active && MP[i].pid > 0);
	/* cam0 riding in cam1's dual process: MP[0].pid is -1 but ch0
	 * IS streaming — reflect that */
	int dual_riding = (CS[0].active && MP[0].pid < 0 && MP[1].pid > 0);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "running", any > 0 || dual_riding);
	blobmsg_add_u8(&b, "recording", REC.active != 0);
	blobmsg_add_u8(&b, "photo", cam_photo_busy != 0);
	blobmsg_add_u8(&b, "led_auto", cam_led_auto != 0);
	blobmsg_add_u32(&b, "session_id", session_id);
	blobmsg_add_u32(&b, "rtsp_port", RTSP_PORT);
	blobmsg_add_u32(&b, "rtsp_port1", RTSP_PORT1);
	int wr = (CS[0].active && CS[0].sink_webrtc &&
		  (MP[0].pid > 0 || dual_riding)) ? WRTC_PORT
		: (CS[1].active && CS[1].sink_webrtc && MP[1].pid > 0) ? WRTC_PORT1
		: 0;
	blobmsg_add_u32(&b, "webrtc_port", wr);
	{
		void *t = blobmsg_open_table(&b, "thermal");

		blobmsg_add_u32(&b, "level", thermal_level);
		blobmsg_add_string(&b, "name", thermal_name[thermal_level]);
		blobmsg_add_u32(&b, "bitrate_cap", thermal_level >= 1 ? thermal_cap : 0);
		blobmsg_close_table(&b, t);
	}
	if (REC.active) {
		void *r = blobmsg_open_table(&b, "record");
		blobmsg_add_string(&b, "id", REC.id);
		blobmsg_add_string(&b, "dir", REC.dir);
		blobmsg_add_u32(&b, "cams", REC.cams);
		blobmsg_add_u32(&b, "segment_s", REC.seg_s);
		blobmsg_add_string(&b, "audio", rec_audio_name[REC.audio]);
		if (REC.audio)
			rec_audio_add(&b);
		blobmsg_add_u32(&b, "elapsed_s", (uint32_t)(time(NULL) - REC.t_start));
		blobmsg_close_table(&b, r);
	}
	void *arr = blobmsg_open_array(&b, "cams");
	for (int i = 0; i < 2; i++) {
		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "id", i);
		int cam_active = CS[i].active &&
			(MP[i].pid > 0 || (i == 0 && dual_riding));
		blobmsg_add_u8(&b, "active", cam_active);
		blobmsg_add_u32(&b, "pid", MP[i].pid > 0 ? MP[i].pid : 0);
		blobmsg_add_u32(&b, "respawn_failures", MP[i].failures);
		add_flip(i);
		if (cam_active)
			blobmsg_add_u64(&b, "frames",
					media_frames(MP[i].pid > 0 ? MP[i].pid : MP[1].pid, i));
		if (CS[i].active) {
			int p = proc_of(i);

			void *m = blobmsg_open_table(&b, "main");
			blobmsg_add_u32(&b, "w", CS[i].w);
			blobmsg_add_u32(&b, "h", CS[i].h);
			blobmsg_add_u32(&b, "fps", CS[i].fps);
			blobmsg_add_u32(&b, "bitrate", CS[i].br);
			blobmsg_add_u32(&b, "bitrate_req", CS[i].br_req);
			blobmsg_close_table(&b, m);
			if (CS[i].clamped)
				blobmsg_add_u8(&b, "clamped", 1);
			blobmsg_add_u8(&b, "paused",
				       p >= 0 && (MP[p].paused_mask >> i & 1));
			blobmsg_add_string(&b, "name", CS[i].name);
			blobmsg_add_u8(&b, "rtsp", CS[i].sink_rtsp);
			int w_on = CS[i].sink_webrtc &&
				(MP[i].pid > 0 || (i == 0 && dual_riding));
			blobmsg_add_u8(&b, "webrtc", w_on);
			blobmsg_add_u32(&b, "webrtc_port",
					w_on ? (i ? WRTC_PORT1 : WRTC_PORT) : 0);
			blobmsg_add_u8(&b, "auth", CS[i].pass[0] != 0);
			blobmsg_add_string(&b, "url", CS[i].url);
		}
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
}

/* White LED auto preference persisted in /etc/regoggles/camera-led.conf;
 * sysd/led.c drives wq:white from camera.state events (steady on stream/photo,
 * slow blink on record) using the configured brightness. */
#define CAM_LED_CONF "/etc/regoggles/camera-led.conf"

static void cam_led_load(void)
{
	FILE *f = fopen(CAM_LED_CONF, "r");
	int v = 1;

	if (f) {
		if (fscanf(f, "%d", &v) == 1)
			cam_led_auto = v ? 1 : 0;
		fclose(f);
	}
}

static void cam_led_save(void)
{
	FILE *f = fopen(CAM_LED_CONF, "w");
	if (f) {
		fprintf(f, "%d\n", cam_led_auto ? 1 : 0);
		fclose(f);
	}
}

static int cam_any_active(void)
{
	return (CS[0].active && (MP[0].pid > 0 || MP[1].pid > 0)) ||
	       (CS[1].active && MP[1].pid > 0) || REC.active;
}

static void state_publish(void)
{
	if (!ctx)
		return;
	status_fill();
	ubus_send_event(ctx, "camera.state", b.head);
}

static int camerad_status(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	status_fill();
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* stream.start {cam, name, pass, main:{w,h,fps,bitrate}, sinks:[...]}
 * — solo cams get a private process; when both run, ONE dual-mode
 * process (cam1's) serves both, cam0 riding inside it */
enum { ST_CAM, ST_CAMS, ST_MAIN, ST_SUB, ST_SINKS, ST_NAME, ST_PASS,
       ST_DMAXH, ST_SMAXH, __ST_MAX };
static const struct blobmsg_policy start_policy[] = {
	[ST_CAM]   = { .name = "cam",   .type = BLOBMSG_TYPE_INT32 },
	[ST_CAMS]  = { .name = "cams",  .type = BLOBMSG_TYPE_ARRAY },
	[ST_MAIN]  = { .name = "main",  .type = BLOBMSG_TYPE_TABLE },
	[ST_SUB]   = { .name = "sub",   .type = BLOBMSG_TYPE_TABLE },
	[ST_SINKS] = { .name = "sinks", .type = BLOBMSG_TYPE_ARRAY },
	[ST_NAME]  = { .name = "name",  .type = BLOBMSG_TYPE_STRING },
	[ST_PASS]  = { .name = "pass",  .type = BLOBMSG_TYPE_STRING },
	[ST_DMAXH] = { .name = "dual_max_h", .type = BLOBMSG_TYPE_INT32 },
	[ST_SMAXH] = { .name = "single_max_h", .type = BLOBMSG_TYPE_INT32 },
};

enum { P_W, P_H, P_FPS, P_BR, __P_MAX };
static const struct blobmsg_policy res_policy[] = {
	[P_W]   = { .name = "w",       .type = BLOBMSG_TYPE_INT32 },
	[P_H]   = { .name = "h",       .type = BLOBMSG_TYPE_INT32 },
	[P_FPS] = { .name = "fps",     .type = BLOBMSG_TYPE_INT32 },
	[P_BR]  = { .name = "bitrate", .type = BLOBMSG_TYPE_INT32 },
};

static int clamp(int v, int lo, int hi, int dflt)
{
	return v < lo || v > hi ? dflt : v;
}

static int parse_res(struct blob_attr *tbl, struct cam_sess *cs, int cam)
{
	struct blob_attr *tb[__P_MAX];
	int n = cam_modes_load(cam);
	int want_w = cs->w, want_h = cs->h;
	int mode_fps = n > 0 ? cam_modes[cam][0].fps : 30;

	/* nested table: blobmsg_data/blobmsg_data_len — blob_data would
	 * include the attribute header and the sub-parse finds nothing */
	blobmsg_parse(res_policy, __P_MAX, tb, blobmsg_data(tbl),
		      blobmsg_data_len(tbl));
	if (tb[P_W])
		want_w = (int)blobmsg_get_u32(tb[P_W]);
	if (tb[P_H])
		want_h = (int)blobmsg_get_u32(tb[P_H]);
	if (tb[P_W] || tb[P_H]) {
		int found = -1;
		for (int k = 0; k < n; k++) {
			int w_ok = !tb[P_W] || cam_modes[cam][k].w == want_w;
			int h_ok = !tb[P_H] || cam_modes[cam][k].h == want_h;
			if (w_ok && h_ok) {
				found = k;
				break;
			}
		}
		if (n > 0) {
			if (found < 0)
				return UBUS_STATUS_INVALID_ARGUMENT;
			cs->w = cam_modes[cam][found].w;
			cs->h = cam_modes[cam][found].h;
			mode_fps = cam_modes[cam][found].fps;
		} else {
			if (want_w < 320 || want_w > 2560 || want_h < 240 || want_h > 1536)
				return UBUS_STATUS_INVALID_ARGUMENT;
			cs->w = want_w;
			cs->h = want_h;
		}
	} else if (n > 0) {
		for (int k = 0; k < n; k++)
			if (cam_modes[cam][k].w == cs->w && cam_modes[cam][k].h == cs->h)
				mode_fps = cam_modes[cam][k].fps;
	}
	if (tb[P_FPS]) {
		int fps = (int)blobmsg_get_u32(tb[P_FPS]);
		if (fps < 5 || fps > mode_fps)
			return UBUS_STATUS_INVALID_ARGUMENT;
		cs->fps = fps;
	} else if (cs->fps > mode_fps) {
		cs->fps = mode_fps;
	}
	if (tb[P_BR]) {
		int br = (int)blobmsg_get_u32(tb[P_BR]);
		if (br < 200000 || br > 12000000)
			return UBUS_STATUS_INVALID_ARGUMENT;
		cs->br_req = br;
	}
	return 0;
}

static int valid_name(const char *n, size_t cap)
{
	size_t len = strnlen(n, cap + 1);
	if (len < 1 || len >= cap)
		return 0;
	for (const char *p = n; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-')
			return 0;
	return 1;
}

static int start_one(struct blob_attr *tb[], int i)
{
	struct cam_sess *cs = &CS[i];
	int n = cam_modes_load(i);

	if (!CS[i].active) {
		if (n > 0) {
			cs->w = cam_modes[i][0].w;
			cs->h = cam_modes[i][0].h;
			cs->fps = cam_modes[i][0].fps;
		} else {
			return UBUS_STATUS_NOT_FOUND;
		}
		cs->br = cs->br_req = 4000000;
		snprintf(cs->name, sizeof(cs->name), "%s", i ? "ch1" : DEF_NAME);
		cs->pass[0] = 0;
		cs->sink_rtsp = 1;
		cs->sink_webrtc = 0;
	}
	if (tb && tb[ST_MAIN]) {
		int r = parse_res(tb[ST_MAIN], cs, i);
		if (r)
			return r;
	}
	cs->cap_h = 0;
	cs->clamped = 0;
	cs->br = br_eff(cs->br_req);
	if (tb && tb[ST_NAME]) {
		const char *n = blobmsg_get_string(tb[ST_NAME]);
		if (!valid_name(n, sizeof(cs->name)))
			return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(cs->name, sizeof(cs->name), "%s", n);
	}
	if (tb && tb[ST_PASS]) {
		const char *pw = blobmsg_get_string(tb[ST_PASS]);
		size_t len = strnlen(pw, sizeof(cs->pass) + 1);
		if (len < 1 || len >= sizeof(cs->pass))
			return UBUS_STATUS_INVALID_ARGUMENT;
		for (const char *p = pw; *p; p++)
			if (*p <= ' ' || *p > '~')
				return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(cs->pass, sizeof(cs->pass), "%s", pw);
	}
	if (tb && tb[ST_SINKS]) {
		struct blob_attr *cur;
		int rem, any = 0;
		cs->sink_rtsp = 0;
		cs->sink_webrtc = 0;
		blobmsg_for_each_attr(cur, tb[ST_SINKS], rem) {
			if (blobmsg_type(cur) != BLOBMSG_TYPE_STRING)
				return UBUS_STATUS_INVALID_ARGUMENT;
			const char *sk = blobmsg_get_string(cur);
			if (!strcmp(sk, "rtsp")) {
				cs->sink_rtsp = 1; any = 1;
			} else if (!strcmp(sk, "webrtc")) {
				cs->sink_webrtc = 1; any = 1;   /* own process+port */
			} else if (!strcmp(sk, "record")) {
				return UBUS_STATUS_NOT_SUPPORTED;   /* C5 */
			} else {
				return UBUS_STATUS_INVALID_ARGUMENT;
			}
		}
		if (!any)
			cs->sink_rtsp = 1;
	}
	cs->active = 1;
	return 0;
}

/* camera-2's MIPI lane is shared with the ToF (tofd, TMUX): ask it before
 * claiming the lane. libubus polls its own socket for the reply (<=300 ms);
 * another start dispatched meanwhile sees `claiming`. 1 = the ToF has the
 * lane (or tofd did not answer), 0 = free. */
enum { TS_STATE, __TS_MAX };
static const struct blobmsg_policy tof_status_policy[] = {
	[TS_STATE] = { .name = "state", .type = BLOBMSG_TYPE_STRING },
};

static void tof_cb(struct ubus_request *r, int type, struct blob_attr *msg)
{
	int *busy = r->priv;
	struct blob_attr *tb[__TS_MAX] = { 0 };

	*busy = 0;
	if (!msg)
		return;
	blobmsg_parse(tof_status_policy, __TS_MAX, tb, blobmsg_data(msg), blobmsg_len(msg));
	if (!tb[TS_STATE] || strcmp(blobmsg_get_string(tb[TS_STATE]), "idle"))
		*busy = 1;
}

static int claiming;

static int tof_busy(void)
{
	struct blob_buf q = { 0 };
	uint32_t id;
	int busy = 1, st;

	st = ubus_lookup_id(ctx, "regoggles.tof", &id);
	if (st != UBUS_STATUS_OK)
		return st != UBUS_STATUS_NOT_FOUND;    /* no tofd = free; no answer = busy */
	blob_buf_init(&q, 0);
	ubus_invoke(ctx, id, "tof.status", q.head, tof_cb, &busy, 300);
	blob_buf_free(&q);
	return busy;
}

/* every start that puts camera-2 on the lane passes here */
static int lane_check(void)
{
	int busy;

	if (claiming)
		return UBUS_STATUS_NO_DATA;
	claiming = 1;
	busy = tof_busy();
	claiming = 0;
	return busy ? UBUS_STATUS_NO_DATA : 0;     /* 409: stop the ToF first */
}

/* what the start came to: the size in force and whether the dual cap moved it */
static void add_cap_fields(struct blob_buf *buf, int cam)
{
	blobmsg_add_u32(buf, "w", CS[cam].w);
	blobmsg_add_u32(buf, "h", CS[cam].h);
	blobmsg_add_u8(buf, "clamped", CS[cam].clamped);
	blobmsg_add_u32(buf, "max_h", CS[cam].cap_h);
}

/* the largest sensor mode not taller than cap_h; -1 when there is none */
static int cap_mode(int cam, int cap_h)
{
	int n = cam_modes_load(cam), best = -1;

	for (int k = 0; k < n; k++) {
		if (cam_modes[cam][k].h > cap_h)
			continue;
		if (best < 0 || cam_modes[cam][k].w > cam_modes[cam][best].w ||
		    (cam_modes[cam][k].w == cam_modes[cam][best].w &&
		     cam_modes[cam][k].h > cam_modes[cam][best].h))
			best = k;
	}
	return best;
}

/* This camera stays under cap_h (the sensor's mode table decides what
 * "under" is); the caller passes the cap for one camera streaming or
 * for both.  A camera that is recording keeps the
 * recording's size — that process must not be restarted. 1 = the mode
 * changed, 0 = nothing to do, -1 = no mode fits. */
static int apply_cap(int cam, int cap_h)
{
	struct cam_sess *cs = &CS[cam];
	int k, changed;

	if (cap_h <= 0 || (REC.active && (REC.cams & (1 << cam)))) {
		cs->cap_h = 0;
		cs->clamped = 0;
		return 0;
	}
	if (cs->h <= cap_h) {
		cs->cap_h = cap_h;    /* within the cap already: the cap still applies */
		return 0;
	}
	k = cap_mode(cam, cap_h);
	if (k < 0)
		return -1;              /* no sensor mode fits: the caller refuses */
	changed = cs->w != cam_modes[cam][k].w || cs->h != cam_modes[cam][k].h;
	cs->cap_h = cap_h;
	cs->clamped = 1;
	cs->w = cam_modes[cam][k].w;
	cs->h = cam_modes[cam][k].h;
	if (cs->fps > cam_modes[cam][k].fps)
		cs->fps = cam_modes[cam][k].fps;
	if (changed)
		fprintf(stderr, "camerad: cam%d capped to %dx%d (max_h %d)\n",
			cam, cs->w, cs->h, cap_h);
	return changed;
}

static int camerad_stream_start(struct ubus_context *c,
				struct ubus_object *obj,
				struct ubus_request_data *req,
				const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__ST_MAX];
	blobmsg_parse(start_policy, __ST_MAX, tb, blob_data(msg),
		      blob_len(msg));

	/* a present-but-wrong-type cam must be rejected, not defaulted
	 * (cam:"x" silently started cam0, bench 2026-11-23) — blobmsg_parse
	 * drops type-mismatched attrs, so re-scan the raw message for it */
	struct blob_attr *cur0;
	int rem0;
	blobmsg_for_each_attr(cur0, msg, rem0) {
		if (!blobmsg_name(cur0) || strcmp(blobmsg_name(cur0), "cam"))
			continue;
		if (blobmsg_type(cur0) != BLOBMSG_TYPE_INT32)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	int cam = tb[ST_CAM] ? (int)blobmsg_get_u32(tb[ST_CAM]) : 0;
	if (tb[ST_CAMS]) {
		/* {cams:[0,1]} = start both (still independent processes) */
		struct blob_attr *cur;
		int rem, n = 0, m[2];
		blobmsg_for_each_attr(cur, tb[ST_CAMS], rem) {
			if (blobmsg_type(cur) != BLOBMSG_TYPE_INT32 || n >= 2)
				return UBUS_STATUS_INVALID_ARGUMENT;
			m[n++] = blobmsg_get_u32(cur);
		}
		if (n == 2 && m[0] == 0 && m[1] == 1)
			cam = -1;
		else if (n == 1 && m[0] >= 0 && m[0] <= 1)
			cam = m[0];
		else
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	/* range FIRST — an out-of-range cam must never index the tables
	 * (cam=999999 segfaulted the first per-cam build) */
	if (cam < -1 || cam > 1)
		return UBUS_STATUS_NOT_FOUND;
	if (tb[ST_SUB])
		return UBUS_STATUS_NOT_SUPPORTED;   /* sub-stream later */
	/* the height caps come from the gateway for clients that are not on
	 * the USB cable: one camera streaming, or both */
	int dmax = tb[ST_DMAXH] ? (int)blobmsg_get_u32(tb[ST_DMAXH]) : 0;
	int smax = tb[ST_SMAXH] ? (int)blobmsg_get_u32(tb[ST_SMAXH]) : 0;

	if (dmax < 0 || dmax > 2160 || smax < 0 || smax > 2160)
		return UBUS_STATUS_INVALID_ARGUMENT;
	int both = cam < 0 || CS[1 - cam].active;
	int cap = both ? dmax : smax;

	int lo = cam < 0 ? 0 : cam, hi = cam < 0 ? 1 : cam;

	if (hi == 1) {
		int lc = lane_check();
		if (lc)
			return lc;
	}
	/* thermal level 2/3: no stream starts (409) */
	if (thermal_level >= 2)
		return UBUS_STATUS_NO_DATA;

	/* the policy holds this camera's sinks off inside a process that is
	 * recording: with the process's own parameters they simply come back
	 * (Q) — a restart would cut the recording */
	if (cam >= 0) {
		int p = proc_of(cam);

		if (p >= 0 && (MP[p].paused_mask & (1 << cam))) {
			struct cam_sess old = CS[cam];
			int r = start_one(tb, cam);

			if (r) {
				CS[cam] = old;
				return r;
			}
			r = apply_cap(cam, cap);
			if (r < 0) {
				CS[cam] = old;
				return UBUS_STATUS_INVALID_ARGUMENT;
			}
			int same = old.w == CS[cam].w && old.h == CS[cam].h &&
				   old.fps == CS[cam].fps &&
				   old.sink_webrtc == CS[cam].sink_webrtc &&
				   !strcmp(old.name, CS[cam].name) &&
				   !strcmp(old.pass, CS[cam].pass);

			if (!same) {
				CS[cam] = old;
				return UBUS_STATUS_NO_DATA;    /* would restart the recording */
			}
			if (sinks_cmd('Q', p, 1 << cam) != 0) {
				CS[cam] = old;
				return UBUS_STATUS_UNKNOWN_ERROR;
			}
			MP[p].paused_mask &= ~(1 << cam);
			if (old.br != CS[cam].br)
				br_dirty |= 1 << cam;
			thermal_flush_br();
			snprintf(CS[cam].url, sizeof(CS[cam].url),
				 "rtsp://<device>:%d/%s", RTSP_PORT1,
				 cam ? (CS[cam].name[0] ? CS[cam].name : "ch1") : DEF_NAME);
			fprintf(stderr, "camerad: thermal: cam%d sinks back in process %d\n",
				cam, (int)MP[p].pid);
			blob_buf_init(&b, 0);
			blobmsg_add_u32(&b, "session_id", session_id);
			blobmsg_add_u32(&b, "pid", MP[p].pid);
			blobmsg_add_string(&b, "url", CS[cam].url);
			ubus_send_reply(c, req, b.head);
			media_publish("camera.stream.up", cam);
			return 0;
		}
	}

	/* cam0 joining/reconfiguring while cam1's dual process runs: ch0
	 * capture lives in THAT process (a second ch0 process starves
	 * cam1's VENC) — load cam0's params, rebuild the dual if anything
	 * the argv depends on changed */
	if (cam == 0 && CS[1].active && MP[1].pid > 0) {
		struct cam_sess old = CS[0];
		int r = start_one(tb, 0);
		if (r)
			return r;
		int capped = apply_cap(0, cap);
		if (capped < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		int other = both ? apply_cap(1, dmax) : 0;
		if (other < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		if (other || !old.active || old.w != CS[0].w || old.h != CS[0].h ||
		    old.fps != CS[0].fps || old.br != CS[0].br ||
		    old.sink_webrtc != CS[0].sink_webrtc) {
			media_kill(1);
			MP[1].want_running = 1;
			if (media_spawn(1)) {
				CS[0].active = 0;
				MP[1].want_running = 0;
				return UBUS_STATUS_UNKNOWN_ERROR;
			}
		}
		snprintf(CS[0].url, sizeof(CS[0].url),
			 "rtsp://<device>:%d/%s", RTSP_PORT1, "ch0");
		blob_buf_init(&b, 0);
		blobmsg_add_u32(&b, "session_id", session_id);
		blobmsg_add_u32(&b, "pid", MP[1].pid);
		blobmsg_add_string(&b, "url", CS[0].url);
		add_cap_fields(&b, 0);
		ubus_send_reply(c, req, b.head);
		return 0;
	}

	if (cam < 0 && CS[1].active && MP[1].pid > 0) {
		/* both requested: drop cam1's dual first so the loop's cam0
		 * iteration never coexists with a second ch0 capturer */
		media_kill(1);
		MP[1].want_running = 1;
	}

	for (int i = lo; i <= hi; i++) {
		if (!cam_present(i))
			return UBUS_STATUS_NOT_FOUND;
		if (both && CS[1 - i].active && apply_cap(1 - i, dmax) < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		int r = start_one(tb, i);
		if (r) {
			CS[i].active = 0;
			return r;
		}
		r = apply_cap(i, cap);
		if (r < 0) {
			CS[i].active = 0;
			return UBUS_STATUS_INVALID_ARGUMENT;
		}
		/* cam1's dual-mode process also captures ch0 → two processes
		 * on the same camera starve cam1's VENC (webrtc gets
		 * nothing). Kill cam0's solo process; cam0 rides inside
		 * cam1's dual process. */
		if (i == 1 && MP[0].pid > 0) {
			media_kill(0);
			CS[0].active = 1;   /* stays active in the dual */
			snprintf(CS[0].url, sizeof(CS[0].url),
				 "rtsp://<device>:%d/%s", RTSP_PORT1, "ch0");
		}
		if (MP[i].pid > 0)
			media_kill(i);   /* param change: own process only */
		MP[i].want_running = 1;
		MP[i].failures = 0;
		if (media_spawn(i)) {
			CS[i].active = 0;
			MP[i].want_running = 0;
			return UBUS_STATUS_UNKNOWN_ERROR;
		}
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "session_id", session_id);
	/* cam0 may ride in cam1's dual process — report the process that
	 * actually serves cam lo */
	blobmsg_add_u32(&b, "pid", MP[lo].pid > 0 ? MP[lo].pid :
			(lo == 0 && MP[1].pid > 0 ? MP[1].pid : 0));
	blobmsg_add_string(&b, "url", CS[lo].url);
	add_cap_fields(&b, lo);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* stream.stop {cam} — only that camera; the sibling keeps streaming */
enum { SP_CAM, __SP_MAX };
static const struct blobmsg_policy stop_policy[] = {
	[SP_CAM] = { .name = "cam", .type = BLOBMSG_TYPE_INT32 },
};

static int camerad_stream_stop(struct ubus_context *c,
			       struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__SP_MAX];
	blobmsg_parse(stop_policy, __SP_MAX, tb, blob_data(msg),
		      blob_len(msg));
	struct blob_attr *cur0;
	int rem0;
	blobmsg_for_each_attr(cur0, msg, rem0) {
		if (!blobmsg_name(cur0) || strcmp(blobmsg_name(cur0), "cam"))
			continue;
		if (blobmsg_type(cur0) != BLOBMSG_TYPE_INT32)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	int cam = tb[SP_CAM] ? (int)blobmsg_get_u32(tb[SP_CAM]) : -1;
	if (cam < -1 || cam > 1)
		return UBUS_STATUS_NOT_FOUND;

	if (cam < 0) {
		if (!CS[0].active && !CS[1].active)
			return UBUS_STATUS_NOT_FOUND;
		for (int i = 0; i < 2; i++)
			CS[i].active = 0;
		/* a process that is recording stays, its sinks go off: a
		 * stream stop must not cut the recording */
		for (int p = 0; p < 2; p++) {
			if (MP[p].pid > 0 && rec_in_process(p))
				hold_sinks(p);
			else
				media_kill(p);
		}
	} else {
		if (!CS[cam].active)
			return UBUS_STATUS_NOT_FOUND;
		int riding = (CS[0].active && MP[0].pid < 0 && MP[1].pid > 0);
		int p = proc_of(cam);

		CS[cam].active = 0;
		if (p >= 0 && rec_in_process(p)) {
			hold_sinks(p);     /* recording: the process stays */
		} else if (riding) {
			/* the dual process serves BOTH — rebuild without the
			 * stopped cam (ch0 capture itself stays either way:
			 * ch1 offline needs ch0 online to init CSI) */
			media_kill(1);
			if (cam == 0 && CS[1].active) {
				MP[1].want_running = 1;
				media_spawn(1);
			} else if (cam == 1) {
				MP[0].want_running = 1;
				media_spawn(0);
			}
		} else {
			media_kill(cam);   /* ONLY this camera */
		}
	}
	state_publish();
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* camera.record.start {cams|cam, segment_s, main{}, dir, audio, mics,
 * gain_db} — the video track of a capture session: MP4s into the caller's
 * session dir `dir` (required), `audio` = "mp4" (AAC track inside every
 * MP4) or "wav" (audio.wav beside them); `mics` = the microphones of the
 * audio track (0 left, 1 right, 2 middle; all three by default) and
 * `gain_db` its record gain (-30..30, 0 by default). Streams that ran
 * before it come back after it. Reply {record_id, dir, segment_s, audio,
 * mics, gain_db} */
enum { RS_CAM, RS_CAMS, RS_SEG, RS_MAIN, RS_DIR, RS_AUDIO, RS_MICS, RS_GAIN,
       __RS_MAX };
static const struct blobmsg_policy rec_start_policy[] = {
	[RS_CAM]   = { .name = "cam",        .type = BLOBMSG_TYPE_INT32 },
	[RS_CAMS]  = { .name = "cams",       .type = BLOBMSG_TYPE_ARRAY },
	[RS_SEG]   = { .name = "segment_s",  .type = BLOBMSG_TYPE_INT32 },
	[RS_MAIN]  = { .name = "main",       .type = BLOBMSG_TYPE_TABLE },
	[RS_DIR]   = { .name = "dir",        .type = BLOBMSG_TYPE_STRING },
	[RS_AUDIO] = { .name = "audio",      .type = BLOBMSG_TYPE_STRING },
	[RS_MICS]  = { .name = "mics",       .type = BLOBMSG_TYPE_ARRAY },
	[RS_GAIN]  = { .name = "gain_db",    .type = BLOBMSG_TYPE_INT32 },
};

/* ── the recording's microphones ───────────────────────────────────
 * The audio track's microphones and gain are the codec's mixer controls
 * ("Mic Mask" and "Record Gain"); media-pipeline opens the stream with
 * whatever they hold, so they are set here before the process records. */

static int rec_mixer_int(const char *name, int set, int *val)
{
	snd_ctl_t *ctl = NULL;
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_info_t *info;
	snd_ctl_elem_value_t *ev;
	char spec[64];
	int r;

	if ((r = snd_ctl_open(&ctl, "hw:0", 0)) < 0)
		return r;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_info_alloca(&info);
	snd_ctl_elem_value_alloca(&ev);
	snprintf(spec, sizeof(spec), "iface=MIXER,name='%s'", name);
	if ((r = snd_ctl_ascii_elem_id_parse(id, spec)) < 0)
		goto out;
	snd_ctl_elem_info_set_id(info, id);
	if ((r = snd_ctl_elem_info(ctl, info)) < 0)
		goto out;
	snd_ctl_elem_value_set_id(ev, id);
	if (!set) {
		if ((r = snd_ctl_elem_read(ctl, ev)) < 0)
			goto out;
		*val = snd_ctl_elem_value_get_integer(ev, 0);
	} else {
		snd_ctl_elem_value_set_integer(ev, 0, *val);
		r = snd_ctl_elem_write(ctl, ev);
	}
out:
	snd_ctl_close(ctl);
	return r;
}

/* the session's microphone selection and gain as method fields */
static void rec_audio_add(struct blob_buf *buf)
{
	void *a = blobmsg_open_array(buf, "mics");

	for (int m = 0; m < 3; m++)
		if (REC.mics & (1 << m))
			blobmsg_add_u32(buf, "", m);
	blobmsg_close_array(buf, a);
	blobmsg_add_u32(buf, "gain_db", REC.gain);
}

/* "mics": microphone ids → the codec's mic mask; -1 on anything but
 * distinct ids 0..2 */
static int rec_mics_parse(struct blob_attr *arr, int *mask)
{
	struct blob_attr *cur;
	int rem;

	*mask = 0;
	blobmsg_for_each_attr(cur, arr, rem) {
		int id;

		if (blobmsg_type(cur) != BLOBMSG_TYPE_INT32)
			return -1;
		id = (int32_t)blobmsg_get_u32(cur);
		if (id < 0 || id > 2 || (*mask & (1 << id)))
			return -1;
		*mask |= 1 << id;
	}
	return *mask ? 0 : -1;
}

/* Apply the session's selection. strict = the caller asked for this value:
 * then the codec must take it. The defaults may fall back to what the
 * companion firmware records (the codec settles that when the stream
 * opens and the control then tells the truth). */
static int rec_audio_select(int mask, int strict_mics, int gain, int strict_gain)
{
	int rc = rec_mixer_int("Mic Mask", 1, &mask);

	if (rc < 0 && (strict_mics || rc != -EOPNOTSUPP))
		goto refused;
	rc = rec_mixer_int("Record Gain", 1, &gain);
	if (rc < 0 && (strict_gain || rc != -EOPNOTSUPP))
		goto refused;
	return 0;
refused:
	fprintf(stderr, "camerad: audio selection mask 0x%x gain %d refused: %s\n",
		mask, gain, snd_strerror(rc));
	return rc == -EBUSY ? UBUS_STATUS_NO_DATA : UBUS_STATUS_NOT_SUPPORTED;
}

/* a session dir under REC_ROOT and nothing deeper */
static int rec_valid_dir(const char *d)
{
	size_t len = strnlen(d, sizeof(REC.dir));

	if (len < REC_ROOT_LEN + 1 || strncmp(d, REC_ROOT "/", REC_ROOT_LEN))
		return 0;
	return rec_valid_id(d + REC_ROOT_LEN);
}

static int rec_audio_code(const char *name)
{
	for (int i = 0; i < 3; i++)
		if (!strcmp(name, rec_audio_name[i]))
			return i;
	return -1;
}

static int camerad_record_start(struct ubus_context *c, struct ubus_object *obj,
				struct ubus_request_data *req, const char *method,
				struct blob_attr *msg)
{
	struct blob_attr *tb[__RS_MAX];
	blobmsg_parse(rec_start_policy, __RS_MAX, tb, blob_data(msg), blob_len(msg));
	if (REC.active)
		return UBUS_STATUS_NO_DATA;      /* one session at a time: 409 */
	if (thermal_level >= 3)
		return UBUS_STATUS_NO_DATA;      /* too hot to capture: 409 */
	int cams = 0;
	if (tb[RS_CAMS]) {
		struct blob_attr *cur; int rem;
		blobmsg_for_each_attr(cur, tb[RS_CAMS], rem) {
			if (blobmsg_type(cur) != BLOBMSG_TYPE_INT32)
				return UBUS_STATUS_INVALID_ARGUMENT;
			int id = (int)blobmsg_get_u32(cur);
			if (id < 0 || id > 1)
				return UBUS_STATUS_NOT_FOUND;
			cams |= 1 << id;
		}
	} else {
		int id = tb[RS_CAM] ? (int)blobmsg_get_u32(tb[RS_CAM]) : 0;
		if (tb[RS_CAM] && blobmsg_type(tb[RS_CAM]) != BLOBMSG_TYPE_INT32)
			return UBUS_STATUS_INVALID_ARGUMENT;
		if (id < 0 || id > 1)
			return UBUS_STATUS_NOT_FOUND;
		cams = 1 << id;
	}
	if (!cams)
		return UBUS_STATUS_INVALID_ARGUMENT;
	/* both cams must be present */
	for (int i = 0; i < 2; i++)
		if ((cams & (1 << i)) && !cam_present(i))
			return UBUS_STATUS_NOT_FOUND;
	int seg = tb[RS_SEG] ? (int)blobmsg_get_u32(tb[RS_SEG]) : 60;
	if (seg < 0 || seg > 86400)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (!tb[RS_DIR] || !rec_valid_dir(blobmsg_get_string(tb[RS_DIR])))
		return UBUS_STATUS_INVALID_ARGUMENT;   /* dir must be a session dir */
	int audio = tb[RS_AUDIO] ? rec_audio_code(blobmsg_get_string(tb[RS_AUDIO])) : 0;
	int mics = 0x07, gain = 0;    /* all three microphones, 0 dB */

	if (audio < 0)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if ((tb[RS_MICS] || tb[RS_GAIN]) && !audio)
		return UBUS_STATUS_INVALID_ARGUMENT;   /* a selection needs an audio track */
	if (tb[RS_MICS] && rec_mics_parse(tb[RS_MICS], &mics))
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[RS_GAIN]) {
		gain = (int32_t)blobmsg_get_u32(tb[RS_GAIN]);
		if (gain < -30 || gain > 30)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (audio) {
		int rc = rec_audio_select(mics, tb[RS_MICS] != NULL, gain,
					  tb[RS_GAIN] != NULL);

		if (rc)
			return rc;
	}
	if (cams & 2) {
		int lc = lane_check();
		if (lc)
			return lc;
	}
	if (rec_free_mb() >= 0 && rec_free_mb() < REC_RESERVE_MB)
		return UBUS_STATUS_NO_DATA;

	snprintf(REC.dir, sizeof(REC.dir), "%s", blobmsg_get_string(tb[RS_DIR]));
	snprintf(REC.id, sizeof(REC.id), "%s", REC.dir + REC_ROOT_LEN);
	REC.seg_s = seg;
	REC.audio = audio;
	REC.mics = mics;
	REC.gain = gain;
	REC.cams = cams;
	REC.t_start = time(NULL);
	REC.start_retries = 0;
	REC.active = 1;
	/* Runtime path: every session cam is already streaming in a running
	 * process → that process opens the recorders in place (no restart,
	 * no blip). Anything else respawns with -r/-R as before. */
	int served[2] = { -1, -1 };
	for (int i = 0; i < 2; i++) {
		if (!(cams & (1 << i)) || !CS[i].active)
			continue;
		served[i] = i == 0 ? (MP[0].pid > 0 ? 0 : (MP[1].pid > 0 ? 1 : -1))
				   : (MP[1].pid > 0 ? 1 : -1);
	}
	REC.runtime = 1;
	for (int i = 0; i < 2; i++)
		if ((cams & (1 << i)) && served[i] < 0)
			REC.runtime = 0;
	for (int p = 0; p < 2 && REC.runtime; p++) {
		int mask = 0;
		for (int i = 0; i < 2; i++)
			if (served[i] == p)
				mask |= 1 << i;
		if (!mask)
			continue;
		char line[320], reply[64];
		snprintf(line, sizeof(line), "R %d %d %d %d %s %d %d", (int)MP[p].pid,
			 mask, seg, audio, REC.dir, mics, gain);
		/* the pipeline answers with the recorders it opened (+ the WAV) */
		int want = __builtin_popcount(mask) + (audio == REC_AUDIO_WAV ? 1 : 0);
		if (rec_runtime_cmd(line, reply, sizeof(reply), 3000) == 0 &&
		    reply[0] == 'R' && atoi(reply + 2) == want) {
			REC.sent[p] = 1;
			REC.pid = MP[p].pid;
		} else
			REC.runtime = 0;
	}
	if (!REC.runtime) {         /* undo a partial start, then respawn */
		for (int p = 0; p < 2; p++) {
			char line[64], reply[64];
			if (!REC.sent[p])
				continue;
			snprintf(line, sizeof(line), "S %d", (int)MP[p].pid);
			rec_runtime_cmd(line, reply, sizeof(reply), 3000);
			REC.sent[p] = 0;
		}
	}
	if (REC.runtime) {
		REC.streams_before = 0;
		fprintf(stderr, "camerad: record start %s cams=0x%x seg=%ds audio=%s dir=%s (runtime)\n",
			REC.id, cams, seg, rec_audio_name[audio], REC.dir);
		goto started;
	}

	/* what was streaming before the session resumes after it */
	REC.streams_before = 0;
	for (int i = 0; i < 2; i++)
		if (CS[i].active && (MP[0].pid > 0 || MP[1].pid > 0))
			REC.streams_before |= 1 << i;

	/* cam1 in the session → ONE dual process serves both cams; else cam0's solo */
	for (int i = 0; i < 2; i++) {
		if (!(cams & (1 << i)) || CS[i].active)
			continue;
		struct blob_attr *stb[__ST_MAX] = { 0 };
		stb[ST_MAIN] = tb[RS_MAIN];      /* idle cam: record-only session */
		int rc = start_one(stb, i);
		if (rc)
			return rc;
	}
	media_kill(0);
	media_kill(1);
	int spawn_cam = (cams & 2) ? 1 : 0;
	int ch0_riding = (spawn_cam == 1 && !CS[0].active);
	if (ch0_riding)
		start_one(NULL, 0);        /* the dual needs ch0 configured */
	MP[spawn_cam].want_running = 1;
	MP[spawn_cam].failures = 0;
	if (media_spawn(spawn_cam)) {
		REC.active = 0;
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	if (ch0_riding)
		CS[0].active = 0;           /* ch0 runs but is not recorded */
	fprintf(stderr, "camerad: record start %s cams=0x%x seg=%ds audio=%s dir=%s\n",
		REC.id, cams, seg, rec_audio_name[audio], REC.dir);
started:
	rec_publish("camera.record.start", NULL, -1, NULL);
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "record_id", REC.id);
	blobmsg_add_string(&b, "dir", REC.dir);
	blobmsg_add_u32(&b, "segment_s", seg);
	blobmsg_add_string(&b, "audio", rec_audio_name[audio]);
	if (audio)
		rec_audio_add(&b);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* the recorders of process p are closed: a process no live stream uses is
 * killed, one that stays gives its held-off sinks back (not at level 2:
 * nothing streams there) */
static void rec_finish_process(int p)
{
	int held = MP[p].paused_mask, live = 0;

	for (int i = 0; i < 2; i++)
		if ((proc_mask(p) >> i & 1) && CS[i].active && !(held >> i & 1))
			live |= 1 << i;
	if (!live) {
		for (int i = 0; i < 2; i++)
			if ((proc_mask(p) >> i & 1) && CS[i].active)
				CS[i].active = 0;
		media_kill(p);
	} else if (held & live) {
		if (sinks_cmd('Q', p, held & live) == 0)
			MP[p].paused_mask &= ~(held & live);
		else
			fprintf(stderr, "camerad: thermal: process %d did not take Q, its sinks stay off\n",
				(int)MP[p].pid);
	}
}

static void rec_stop(const char *reason)
{
	if (!REC.active)
		return;
	uloop_timeout_cancel(&rec_watch_to);
	if (REC.runtime) {           /* seal in place, the streams keep running */
		int ok = 1;
		for (int p = 0; p < 2; p++) {
			char line[64], reply[64];
			if (!REC.sent[p])
				continue;
			snprintf(line, sizeof(line), "S %d", (int)MP[p].pid);
			if (rec_runtime_cmd(line, reply, sizeof(reply), 10000) != 0 ||
			    reply[0] != 'S')
				ok = 0;
			REC.sent[p] = 0;
			if (ok)
				rec_finish_process(p);
		}
		REC.runtime = 0;
		if (ok) {
			REC.active = 0;
			fprintf(stderr, "camerad: record stop %s (%s, runtime)\n", REC.id, reason);
			rec_publish("camera.record.stop", NULL, -1, reason);
			state_publish();
			return;
		}
		/* no answer: fall through and take the process down */
	}
	/* the pipeline seals its files on SIGTERM; give it the grace */
	for (int i = 0; i < 2; i++) {
		if (!(REC.cams & (1 << i)))
			continue;
		MP[i].want_running = 0;
		media_kill(i);
		CS[i].active = 0;
	}
	REC.active = 0;
	fprintf(stderr, "camerad: record stop %s (%s)\n", REC.id, reason);
	rec_publish("camera.record.stop", NULL, -1, reason);
	rec_resume_streams();
}

/* the streams that ran before the session come back without the record sink */
static void rec_resume_streams(void)
{
	int res = REC.streams_before;

	REC.streams_before = 0;
	if (thermal_level >= 2)
		return;                 /* nothing streams at this level */
	if (res & 2) {
		if (res & 1)
			CS[0].active = 1;
		CS[1].active = 1;
		MP[1].want_running = 1;
		MP[1].failures = 0;
		media_spawn(1);
	} else if (res & 1) {
		CS[0].active = 1;
		MP[0].want_running = 1;
		MP[0].failures = 0;
		media_spawn(0);
	}
}

/* ── thermal: following sysd ───────────────────────────────────── */

static void thermal_update(int level, int cap)
{
	int prev = thermal_level;

	if (level == prev && cap == thermal_cap)
		return;
	thermal_level = level;
	thermal_cap = cap;
	fprintf(stderr, "camerad: thermal %s -> %s (bitrate cap %d)\n",
		thermal_name[prev], thermal_name[level], cap);

	/* 1: every encoder in place — the streams and the recording carry on */
	for (int i = 0; i < 2; i++) {
		int eff = br_eff(CS[i].br_req);

		if (!CS[i].active || eff == CS[i].br)
			continue;
		CS[i].br = eff;
		br_dirty |= 1 << i;
		fprintf(stderr, "camerad: thermal: cam%d bitrate %d -> %d\n", i,
			CS[i].br_req, eff);
	}
	thermal_flush_br();

	/* 2: streams */
	if (level >= 2) {
		thermal_streams_off();
		if (prev < 2)
			for (int i = 0; i < 2; i++) {
				int p = proc_of(i);

				if (!CS[i].active)
					continue;
				media_publish_reason("camera.stream.down", i, "thermal");
				/* its process was killed: the stream is gone for good */
				if (p < 0 || !(MP[p].paused_mask & (1 << i)))
					CS[i].active = 0;
				REC.streams_before &= ~(1 << i);
			}
	} else if (prev >= 2) {
		/* the streams the policy held off come back in the same process */
		unsigned held = 0;

		for (int i = 0; i < 2; i++) {
			int p = proc_of(i);

			if (CS[i].active && p >= 0 && (MP[p].paused_mask >> i & 1))
				held |= 1 << i;
		}
		thermal_sinks_on();
		for (int i = 0; i < 2; i++) {
			int p = proc_of(i);

			if ((held >> i & 1) && p >= 0 && !(MP[p].paused_mask & (1 << i)))
				media_publish("camera.stream.up", i);
		}
	}

	/* 3: capture */
	if (level >= 3 && prev < 3 && REC.active)
		rec_stop("thermal");

	state_publish();
}

enum { TH_LEVEL, TH_LIMITS, __TH_MAX };
static const struct blobmsg_policy thermal_policy[] = {
	[TH_LEVEL]  = { .name = "level",  .type = BLOBMSG_TYPE_INT32 },
	[TH_LIMITS] = { .name = "limits", .type = BLOBMSG_TYPE_TABLE },
};
enum { LM_BITRATE, __LM_MAX };
static const struct blobmsg_policy limits_policy[] = {
	[LM_BITRATE] = { .name = "bitrate", .type = BLOBMSG_TYPE_INT32 },
};

static void thermal_parse(struct blob_attr *msg, int *level, int *cap)
{
	struct blob_attr *tb[__TH_MAX] = { 0 }, *lb[__LM_MAX] = { 0 };

	*level = 0;
	*cap = 0;
	if (!msg)
		return;
	blobmsg_parse(thermal_policy, __TH_MAX, tb, blobmsg_data(msg), blobmsg_len(msg));
	if (tb[TH_LEVEL])
		*level = clamp(blobmsg_get_u32(tb[TH_LEVEL]), 0, 3, 0);
	if (tb[TH_LIMITS])
		blobmsg_parse(limits_policy, __LM_MAX, lb, blobmsg_data(tb[TH_LIMITS]),
			      blobmsg_data_len(tb[TH_LIMITS]));
	if (lb[LM_BITRATE])
		*cap = (int)blobmsg_get_u32(lb[LM_BITRATE]);
}

static void thermal_recv(struct ubus_context *c, struct ubus_event_handler *ev,
			 const char *type, struct blob_attr *msg)
{
	int level, cap;

	(void)c;
	(void)ev;
	(void)type;
	thermal_parse(msg, &level, &cap);
	thermal_update(level, cap);
}

static struct ubus_event_handler thermal_ev;
static int thermal_tries;
static void thermal_sync(struct uloop_timeout *t);
static struct uloop_timeout thermal_to = { .cb = thermal_sync };

static void thermal_cb(struct ubus_request *r, int type, struct blob_attr *msg)
{
	int *got = r->priv;          /* level, cap, answered */

	(void)type;
	if (!msg)
		return;
	thermal_parse(msg, &got[0], &got[1]);
	got[2] = 1;
}

/* the level once at start: sysd may come up after camerad */
static void thermal_sync(struct uloop_timeout *t)
{
	struct blob_buf q = { 0 };
	uint32_t id;
	int got[3] = { 0, 0, 0 };

	(void)t;
	if (ubus_lookup_id(ctx, "regoggles.system", &id) == UBUS_STATUS_OK) {
		blob_buf_init(&q, 0);
		ubus_invoke(ctx, id, "sys.thermal", q.head, thermal_cb, got, 500);
		blob_buf_free(&q);
	}
	if (got[2]) {
		thermal_update(got[0], got[1]);
		return;
	}
	if (++thermal_tries < 10) {
		uloop_timeout_set(&thermal_to, 2000);
		return;
	}
	fprintf(stderr, "camerad: thermal: no answer from sysd, acting as level 0\n");
}

static int camerad_record_stop(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req, const char *method,
			       struct blob_attr *msg)
{
	if (!REC.active)
		return UBUS_STATUS_NOT_FOUND;
	rec_stop("user");
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "record_id", REC.id);
	blobmsg_add_string(&b, "dir", REC.dir);
	ubus_send_reply(c, req, b.head);
	return 0;
}

enum { FL_CAM, FL_H, FL_V, __FL_MAX };
static const struct blobmsg_policy flip_policy[] = {
	[FL_CAM] = { .name = "cam",   .type = BLOBMSG_TYPE_INT32 },
	[FL_H]   = { .name = "hflip", .type = BLOBMSG_TYPE_BOOL },
	[FL_V]   = { .name = "vflip", .type = BLOBMSG_TYPE_BOOL },
};

/* camera.flip.set {cam, hflip?, vflip?}: the sensor's readout orientation
 * (mirror / flip / both = 180°) for one camera. Takes effect at that
 * camera's next stream start; kept across reboots. */
static int camerad_flip_set(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__FL_MAX];
	int cam, v, base;

	blobmsg_parse(flip_policy, __FL_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[FL_CAM])
		return UBUS_STATUS_INVALID_ARGUMENT;
	cam = (int)blobmsg_get_u32(tb[FL_CAM]);
	if (cam < 0 || cam > 1)
		return UBUS_STATUS_INVALID_ARGUMENT;
	v = flip_read(cam);
	if (v < 0)
		return UBUS_STATUS_NOT_FOUND;      /* kernel without the knob */
	base = flip_baseline(cam);
	v ^= base;                             /* relative to an upright picture */
	if (tb[FL_H])
		v = (v & ~1) | (blobmsg_get_bool(tb[FL_H]) ? 1 : 0);
	if (tb[FL_V])
		v = (v & ~2) | (blobmsg_get_bool(tb[FL_V]) ? 2 : 0);
	if (flip_write(cam, v ^ base))
		return UBUS_STATUS_UNKNOWN_ERROR;
	flip_save(cam, v ^ base);
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "cam", cam);
	blobmsg_add_u8(&b, "hflip", v & 1);
	blobmsg_add_u8(&b, "vflip", (v >> 1) & 1);
	return ubus_send_reply(c, req, b.head);
}

/* Single-shot JPEG via media-pipeline -J; caller guarantees the sensor/ISP is
 * idle. Returns file size in bytes, or -1 on failure. */
static int photo_shot_exec(int cam, int w, int h, int quality,
			   const char *out)
{
	if (cam == 1) {
		if (tof_busy())
			return -1;
		media_link_set("vl53l9_mipi", "sunxi_mipi.1", 0);
		media_link_set("sc1220iot_mipi_2", "sunxi_mipi.1", 1);
	}
	char cstr[8], wstr[12], hstr[12], qstr[8], wflag[8], hflag[8];
	snprintf(cstr, sizeof(cstr), "%d", cam);
	snprintf(wstr, sizeof(wstr), "%d", w);
	snprintf(hstr, sizeof(hstr), "%d", h);
	snprintf(qstr, sizeof(qstr), "%d", quality);
	snprintf(wflag, sizeof(wflag), "-W%d", cam);
	snprintf(hflag, sizeof(hflag), "-H%d", cam);

	pid_t pid = fork();
	if (pid < 0)
		return -1;
	cam_photo_busy = 1;
	state_publish();
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, 0);
			dup2(devnull, 1);
			dup2(devnull, 2);
			if (devnull > 2)
				close(devnull);
		}
		execl(MEDIA_BIN, MEDIA_BIN, "-J", cstr, out,
		      wflag, wstr, hflag, hstr, "-q", qstr, (char *)NULL);
		_exit(127);
	}
	int status = 0, done = 0;
	for (int t = 0; t < 80; t++) {
		if (waitpid(pid, &status, WNOHANG) == pid) {
			done = 1;
			break;
		}
		usleep(100 * 1000);
	}
	if (!done) {
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
	}
	cam_photo_busy = 0;
	state_publish();

	struct stat st;
	if (stat(out, &st) == 0 && st.st_size > 0)
		return (int)st.st_size;
	unlink(out);
	return -1;
}

/* camera.photo.capture {cam?, quality?, dir?} — single-shot full-res JPEG when
 * idle or streaming (briefly pauses and resumes a non-recording stream); while
 * recording uses /tmp/rg-snap-<cam> if available or returns E_STATE. */
enum { PH_CAM, PH_QUAL, PH_DIR, __PH_MAX };
static const struct blobmsg_policy photo_policy[__PH_MAX] = {
	[PH_CAM]  = { .name = "cam",     .type = BLOBMSG_TYPE_INT32 },
	[PH_QUAL] = { .name = "quality", .type = BLOBMSG_TYPE_INT32 },
	[PH_DIR]  = { .name = "dir",     .type = BLOBMSG_TYPE_STRING },
};

static int camerad_photo_capture(struct ubus_context *c, struct ubus_object *obj,
				 struct ubus_request_data *req, const char *method,
				 struct blob_attr *msg)
{
	struct blob_attr *tb[__PH_MAX] = { 0 };
	int cam = 0, quality = 85;
	const char *req_dir = NULL;
	char sid[48], dir[192], out[240], fname[24];
	int w = 2000, h = 1488;
	int own_session = 0;

	(void)obj; (void)method;
	blobmsg_parse(photo_policy, __PH_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[PH_CAM])
		cam = (int)blobmsg_get_u32(tb[PH_CAM]);
	if (cam < 0 || cam > 1)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[PH_QUAL])
		quality = (int)blobmsg_get_u32(tb[PH_QUAL]);
	if (quality < 10 || quality > 99)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (!cam_present(cam))
		return UBUS_STATUS_NOT_FOUND;
	if (thermal_level >= 3)
		return UBUS_STATUS_NO_DATA;

	int n = cam_modes_load(cam);
	if (n > 0) {
		w = cam_modes[cam][0].w;
		h = cam_modes[cam][0].h;
	}

	if (tb[PH_DIR]) {
		req_dir = blobmsg_get_string(tb[PH_DIR]);
		if (!req_dir || !req_dir[0] || strstr(req_dir, ".."))
			return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(dir, sizeof(dir), "%s", req_dir);
		const char *sl = strrchr(dir, '/');
		snprintf(sid, sizeof(sid), "%s", sl && sl[1] ? sl + 1 : "photo");
	} else {
		time_t now = time(NULL);
		struct tm tm;
		localtime_r(&now, &tm);
		snprintf(sid, sizeof(sid), "%04d%02d%02d-%02d%02d%02d-p%d",
			 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			 tm.tm_hour, tm.tm_min, tm.tm_sec, cam);
		snprintf(dir, sizeof(dir), "/mnt/UDISK/recordings/%s", sid);
		mkdir("/mnt/UDISK/recordings", 0755);
		mkdir(dir, 0755);
		own_session = 1;
	}
	snprintf(fname, sizeof(fname), "cam%d.jpg", cam);
	snprintf(out, sizeof(out), "%s/%s", dir, fname);

	int bytes = -1;
	int p = proc_of(cam);
	if ((REC.active && (REC.cams & (1 << cam))) ||
	    (CS[cam].active && p >= 0 && MP[p].pid > 0)) {
		/* non-stop capture via on-demand secondary VIPP (vipp8/vipp9):
		 * never pauses preview or recording */
		char sreq[64], sok[72], line[512];
		int rw = CS[cam].w > 0 ? CS[cam].w : w;
		int rh = CS[cam].h > 0 ? CS[cam].h : h;
		snprintf(sreq, sizeof(sreq), "/tmp/rg-snap-%d", cam);
		snprintf(sok, sizeof(sok), "/tmp/rg-snap-%d.ok", cam);
		unlink(sok);
		FILE *f = fopen(sreq, "w");
		if (f) {
			fprintf(f, "%s %d %d %d\n", out, rw, rh, quality);
			fclose(f);
			for (int t = 0; t < 45; t++) {
				usleep(100 * 1000);
				FILE *o = fopen(sok, "r");
				if (!o)
					continue;
				int got = fgets(line, sizeof(line), o) != NULL;
				fclose(o);
				unlink(sok);
				if (got && strncmp(line, "ERR", 3) != 0) {
					char rpath[256];
					int rb = 0, gw = 0, gh = 0;
					int nf = sscanf(line, "%255s %d %d %d",
							rpath, &rb, &gw, &gh);
					if (nf >= 2 && rb > 0) {
						bytes = rb;
						if (nf >= 4 && gw > 0 && gh > 0) {
							w = gw;
							h = gh;
						}
					}
				}
				break;
			}
		}
		if (bytes <= 0) {
			unlink(sreq);
			if (own_session)
				rmdir(dir);
			return UBUS_STATUS_NO_DATA;
		}
	} else {
		if (cam == 1 && tof_busy()) {
			if (own_session)
				rmdir(dir);
			return UBUS_STATUS_NO_DATA;
		}
		bytes = photo_shot_exec(cam, w, h, quality, out);
		if (bytes <= 0) {
			if (own_session)
				rmdir(dir);
			return UBUS_STATUS_UNKNOWN_ERROR;
		}
	}

	if (own_session) {
		char mf[256];
		struct timeval tv;
		gettimeofday(&tv, NULL);
		long long ms = (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
		snprintf(mf, sizeof(mf), "%s/session.json", dir);
		FILE *f = fopen(mf, "w");
		if (f) {
			fprintf(f, "{\"schema\":3,\"id\":\"%s\",\"state\":\"closed\",\"types\":[\"photo%d\"],"
				   "\"t_start_ms\":%lld,\"t_end_ms\":%lld}\n",
				sid, cam, ms, ms);
			fclose(f);
		}
	}

	blob_buf_init(&evt_b, 0);
	blobmsg_add_string(&evt_b, "id", sid);
	blobmsg_add_u32(&evt_b, "cam", cam);
	blobmsg_add_string(&evt_b, "file", fname);
	blobmsg_add_string(&evt_b, "path", out);
	blobmsg_add_u32(&evt_b, "bytes", bytes);
	blobmsg_add_u32(&evt_b, "w", w);
	blobmsg_add_u32(&evt_b, "h", h);
	blobmsg_add_string(&evt_b, "thumb", fname);
	ubus_send_event(ctx, "camera.photo.done", evt_b.head);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_string(&b, "id", sid);
	blobmsg_add_u32(&b, "cam", cam);
	blobmsg_add_string(&b, "file", fname);
	blobmsg_add_string(&b, "path", out);
	blobmsg_add_u32(&b, "bytes", bytes);
	blobmsg_add_u32(&b, "w", w);
	blobmsg_add_u32(&b, "h", h);
	blobmsg_add_string(&b, "thumb", fname);
	return ubus_send_reply(c, req, b.head);
}

enum { CL_AUTO, __CL_MAX };
static const struct blobmsg_policy cam_led_policy[__CL_MAX] = {
	[CL_AUTO] = { .name = "auto", .type = BLOBMSG_TYPE_BOOL },
};

static int camerad_led(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__CL_MAX] = { 0 };

	(void)obj; (void)method;
	blobmsg_parse(cam_led_policy, __CL_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[CL_AUTO]) {
		cam_led_auto = blobmsg_get_bool(tb[CL_AUTO]) ? 1 : 0;
		cam_led_save();
		state_publish();
	}
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "auto", cam_led_auto != 0);
	blobmsg_add_u8(&b, "on", cam_led_auto && (cam_any_active() || cam_photo_busy));
	return ubus_send_reply(c, req, b.head);
}

static const struct ubus_method camerad_methods[] = {
	UBUS_METHOD_NOARG("camera.list", camerad_list),
	UBUS_METHOD("camera.flip.set", camerad_flip_set, flip_policy),
	UBUS_METHOD_NOARG("camera.status", camerad_status),
	UBUS_METHOD("camera.stream.start", camerad_stream_start,
		    start_policy),
	UBUS_METHOD("camera.stream.stop", camerad_stream_stop,
		    stop_policy),
	UBUS_METHOD("camera.record.start", camerad_record_start,
		    rec_start_policy),
	UBUS_METHOD_NOARG("camera.record.stop", camerad_record_stop),
	UBUS_METHOD("camera.photo.capture", camerad_photo_capture,
		    photo_policy),
	UBUS_METHOD("camera.led", camerad_led, cam_led_policy),
};

static struct ubus_object_type camerad_type =
	UBUS_OBJECT_TYPE("regoggles.camera", camerad_methods);

static struct ubus_object camerad_obj = {
	.name = "regoggles.camera",
	.type = &camerad_type,
	.methods = camerad_methods,
	.n_methods = ARRAY_SIZE(camerad_methods),
};

static void conn_lost(struct ubus_context *c)
{
	fprintf(stderr, "camerad: ubus connection LOST, exiting\n");
	uloop_end();
}

static void fatalsig(int sig)
{
	(void)sig;
	uloop_end();      /* main seals the files and stops the pipeline */
}

int main(void)
{
	regoggles_version_publish("regoggles-camerad");
	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	signal(SIGTERM, fatalsig);
	signal(SIGINT, fatalsig);
	uloop_init();
	MP[0].pid = MP[1].pid = -1;
	flip_restore();
	cam_led_load();

	int tries = 0;
	do {
		ctx = ubus_connect(NULL);
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "camerad: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ctx->connection_lost = conn_lost;
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &camerad_obj)) {
		fprintf(stderr, "camerad: ubus_add_object failed\n");
		return 1;
	}
	/* sysd publishes sys.module.N on ubusd's event bus */
	memset(&module_ev, 0, sizeof(module_ev));
	module_ev.cb = module_recv;
	if (ubus_register_event_handler(ctx, &module_ev, "sys.module.1") != 0)
		fprintf(stderr, "camerad: cannot follow extension slot 1\n");
	/* sysd's thermal policy: events, and the level once at start */
	memset(&thermal_ev, 0, sizeof(thermal_ev));
	thermal_ev.cb = thermal_recv;
	if (ubus_register_event_handler(ctx, &thermal_ev, "sys.thermal") != 0)
		fprintf(stderr, "camerad: cannot follow the thermal policy\n");
	uloop_timeout_set(&thermal_to, 100);
	slot1_to.cb = slot1_init;
	uloop_timeout_set(&slot1_to, 100);
	media_kill_strays();
	state_publish();
	fprintf(stderr, "camerad: up (regoggles.camera)\n");
	uloop_run();
	if (REC.active) {
		/* stopped mid-session: the files seal, the session is cut */
		for (int i = 0; i < 2; i++) {
			if (!(REC.cams & (1 << i)))
				continue;
			MP[i].want_running = 0;
			media_kill(i);
		}
		REC.active = 0;
	}
	media_kill(0);
	media_kill(1);
	CS[0].active = CS[1].active = 0;
	cam_photo_busy = 0;
	state_publish();
	ubus_free(ctx);
	uloop_done();
	return 0;
}
