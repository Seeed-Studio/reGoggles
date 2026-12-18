/* audiod — reGoggles audio plane (ubus object regoggles.audio).
 *
 * Capture for sessions WITHOUT a video track. The ALSA device (hw:0,0:
 * 16 kHz, 4-slot TDM, S16_LE — fixed by the WQ I2S link) has a single
 * subdevice and media-pipeline owns it whenever a camera streams: a
 * session with video takes its audio from media-pipeline's capture (the
 * merged AAC track or the 4-slot WAV). This daemon opens ALSA itself
 * only for audio-only sessions and closes it when the recording stops
 * (the WQ gate no longer latches on CLOSE).
 *
 * Recording: <session dir>/audio.wav — all four slots — plus
 * audio.timing: "<frame> <boottime ns>", first line = the first frame of
 * the file, then a point per 10 s. audio.record.start {enc, mics, gain_db}
 * picks the coprocessor's record path through the codec mixer controls:
 * "Mic ENC" off (default) = the mics pass through unprocessed, on = its
 * ENC 3.0 outputs one processed channel in slot 0 (the other slots are
 * silent); "Mic Mask" takes `mics` (0 left, 1 right, 2 middle; all three
 * by default, each in its own slot, the rest digital zero) and "Record
 * Gain" takes `gain_db` (-30..30, 0 by default).
 * The companion firmware before 2026121005 starts its transmitter rotated
 * inside the TDM frame (fixed on the WQ side): the slots outside the
 * mic mask are digital silence and where they sit names the rotation, so
 * the first periods are held until enough signal is in and the file
 * always holds the canonical order (same guard as media-pipeline's
 * rec_audio.c).
 * Playback (audio.play): a music-library WAV or a session's audio.wav
 * through the WQ play bridge. The codec driver owns the bridge (PCM open
 * sends AUDIO_STREAM_CTL play, close sends CLOSE). The link is 4-slot TDM
 * at 16 kHz frames in both directions; the play path is 16 kHz stereo in
 * slots 0 and 1, and the chip ignores slots 2 and 3 (bench 11-30: a tone
 * in slot 2 or 3 alone is silent; slot 0 plus an inverted slot 2 plays).
 * Any 16-bit PCM WAV plays: it is reduced to stereo (a session's 4-ch
 * WAV: the three mics mixed, both ears — as the console's page player
 * does), low-passed when the source is above 16 kHz, and resampled to
 * 16 kHz here. Record and play may run at once (full duplex). Every
 * transition is published as `audio.state` with the full audio.status
 * body (api-conventions 状态复制).
 * Volume (audio.volume.get / set): the codec's Music / Voice / Tone volume
 * controls, -96..-12 dB; what was set is kept in /etc/regoggles/audio.conf
 * and applied again at start (the companion keeps its volume in RAM only). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <ctype.h>
#include <math.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <alsa/asoundlib.h>
#include <regoggles_version.h>

#define REC_ROOT "/mnt/UDISK/recordings"
#define REC_ROOT_LEN (sizeof(REC_ROOT))
#define MUSIC_ROOT "/mnt/UDISK/music"   /* uploaded music, played by name */
#define MUSIC_NAME_MAX 64             /* bytes; valid_name() enforces it (about 21 CJK chars) */
#define SESSION_ID_MAX 32             /* session id: YYYYMMDD-HHMMSS is 15; valid_id() enforces it */
#define DEV "hw:0,0"
#define RATE 16000
#define SLOTS 4
#define FRAME_BYTES (SLOTS * 2)
#define PERIOD 1024                 /* frames per read = one timing stamp */
#define PERIODS 8
#define NS_FRAME 62500LL
#define TIMING_STEP 160000          /* frames between timing points: 10 s */
#define GAP_NS 20000000LL
#define OPEN_WAIT_MS 600            /* the previous capture winding down */
#define OUT_RATE 16000              /* stereo samples per second the play pipe takes */
#define PLAY_SRC_FRAMES 1024        /* source frames per chunk */
#define HOLD 16                     /* periods held before the layout is given up */
#define LIVE 2048                   /* live frames that name the layout */

/* companion CAP_QUERY capability bits (the codec driver's WQ_CAP_*) */
#define WQ_CAP_MIC_MASK		(1U << 12)	/* Mic Mask selects any set of mics */
#define WQ_CAP_REC_GAIN		(1U << 13)	/* takes a record gain */
#define WQ_CAP_RAW_MIC3		(1U << 14)	/* records all three mics raw */

static struct ubus_context *ctx;
static struct blob_buf b;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond;         /* monotonic; "the capture thread is gone" */
static pthread_t cap_th;
static int cap_running;             /* the capture thread is alive */
static int rec_enc;                 /* current/last recording: 1 = ENC single channel */
static int rec_mic_mask = 0x07;     /* current/last recording: a bit per mic it records */
static int rec_gain_db;             /* current/last recording: record gain */
static uint32_t audio_caps;         /* companion CAP_QUERY cap mask (0 = not known) */
static volatile int recording;      /* a recording is open (thread reads it) */
static int rec_fd = -1;             /* audio.wav; only the capture thread writes */
static int timing_fd = -1;
static char rec_dir[96];               /* session dir; valid_dir() keeps it shorter than this */
static volatile long long rec_frames;
static char rec_error[96];
static pthread_t play_th;
static volatile int playing;          /* a playback is running (thread reads it) */
static volatile int play_stop;        /* audio.play.stop asked */
static volatile int play_paused;      /* audio.play.pause: the thread holds the position */
static char play_file[MUSIC_NAME_MAX + 1];   /* what plays: a music name or "audio.wav" */
static char play_id[SESSION_ID_MAX + 1];      /* the session it belongs to ("" = music) */
static long long play_total;          /* seconds in the file (x10) */
static volatile long long play_pos;   /* stereo frames written */
static char play_error[96];
static int wake_fds[2] = { -1, -1 };  /* capture thread → event loop */
static struct uloop_fd wake_ufd;

static long long boottime_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ── state: one body for audio.status and audio.state ───────────── */

static void volume_add(void);

static int mixer_int(const char *name, int set, int *val);

static void status_fill(void)
{
	char dir[sizeof(rec_dir)], err[sizeof(rec_error)];
	int rec, up, mask = rec_mic_mask, gain = rec_gain_db, v;
	long long frames;

	pthread_mutex_lock(&lock);
	rec = recording;
	up = cap_running;
	frames = rec_frames;
	memcpy(dir, rec_dir, sizeof(dir));
	memcpy(err, rec_error, sizeof(err));
	pthread_mutex_unlock(&lock);

	/* the mixer is the truth: the capture thread reads it back only once its
	 * first data is in, and a video session's audio (media-pipeline) sets it too */
	if (!rec_enc && mixer_int("Mic Mask", 0, &v) == 0)
		mask = v;
	if (mixer_int("Record Gain", 0, &v) == 0)
		gain = v;

	int play = playing;
	char file[sizeof(play_file)], id[sizeof(play_id)];
	long long ppos = play_pos;

	pthread_mutex_lock(&lock);
	memcpy(file, play_file, sizeof(file));
	memcpy(id, play_id, sizeof(id));
	pthread_mutex_unlock(&lock);

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "engine", (up || play) ? "up" : "idle");
	blobmsg_add_string(&b, "mode", rec && play ? "record+play" :
			   rec ? "record" : play ? "play" : "idle");
	blobmsg_add_u8(&b, "recording", rec);
	blobmsg_add_string(&b, "rec_file", rec ? "audio.wav" : "");
	blobmsg_add_string(&b, "rec_dir", rec ? dir : "");
	blobmsg_add_double(&b, "rec_seconds",
			   (double)(long long)((double)frames / RATE * 10 + 0.5) / 10.0);
	blobmsg_add_u8(&b, "playing", play);
	blobmsg_add_u8(&b, "paused", play && play_paused != 0);
	blobmsg_add_string(&b, "play_file", play ? file : "");
	blobmsg_add_string(&b, "play_id", play ? id : "");
	blobmsg_add_double(&b, "play_seconds", play ? (double)play_total / 10.0 : 0.0);
	blobmsg_add_double(&b, "play_pos", play ?
			   (double)(long long)((double)ppos / OUT_RATE * 10 + 0.5) / 10.0 : 0.0);
	blobmsg_add_u8(&b, "duplex", rec && play);
	blobmsg_add_u8(&b, "enc", rec_enc);
	{
		static const char *const mic_name[3] = { "left", "right", "middle" };
		void *a = blobmsg_open_array(&b, "mics");

		for (int m = 0; m < 3; m++) {
			void *t = blobmsg_open_table(&b, "");

			blobmsg_add_u32(&b, "id", m);
			blobmsg_add_string(&b, "name", mic_name[m]);
			blobmsg_close_table(&b, t);
		}
		blobmsg_close_array(&b, a);
		if (!rec_enc) {
			a = blobmsg_open_array(&b, "mic_selected");
			for (int m = 0; m < 3; m++)
				if (mask & (1 << m))
					blobmsg_add_u32(&b, "", m);
			blobmsg_close_array(&b, a);
		}
	}
	blobmsg_add_u32(&b, "rec_gain_db", gain);
	blobmsg_add_u8(&b, "mic_select", !!(audio_caps & WQ_CAP_MIC_MASK));
	blobmsg_add_u8(&b, "mic_three", !!(audio_caps & WQ_CAP_RAW_MIC3));
	blobmsg_add_u8(&b, "gain_ok", !!(audio_caps & WQ_CAP_REC_GAIN));
	volume_add();
	void *f = blobmsg_open_table(&b, "format");
	blobmsg_add_u32(&b, "rate", RATE);
	blobmsg_add_u32(&b, "channels", SLOTS);
	blobmsg_add_u32(&b, "bits", 16);
	blobmsg_close_table(&b, f);
	if (err[0])
		blobmsg_add_string(&b, "error", err);
}

static void state_publish(void)
{
	status_fill();
	ubus_send_event(ctx, "audio.state", b.head);
}

static void wake_cb(struct uloop_fd *ufd, unsigned int events)
{
	char buf[16];

	(void)events;
	while (read(ufd->fd, buf, sizeof(buf)) > 0)
		;
	state_publish();              /* a recording was cut under us */
}

static void wake_loop(void)
{
	if (wake_fds[1] >= 0 && write(wake_fds[1], "c", 1) < 0)
		;
}

/* ── WAV ────────────────────────────────────────────────────────── */

static void put32(unsigned char *p, unsigned int v)
{
	p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static void put16(unsigned char *p, unsigned int v)
{
	p[0] = v; p[1] = v >> 8;
}

static void wav_header(unsigned char *h, unsigned int data_len)
{
	unsigned frame = FRAME_BYTES;

	memcpy(h, "RIFF", 4); put32(h + 4, 36 + data_len);
	memcpy(h + 8, "WAVEfmt ", 8);
	put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, SLOTS);
	put32(h + 24, RATE); put32(h + 28, RATE * frame);
	put16(h + 32, frame); put16(h + 34, 16);
	memcpy(h + 36, "data", 4); put32(h + 40, data_len);
}

static void wav_seal(int fd, long long frames)
{
	unsigned char h[44];

	wav_header(h, frames * FRAME_BYTES > 0xffffffffLL ? 0xffffffffu
		 : (unsigned int)(frames * FRAME_BYTES));
	if (lseek(fd, 0, SEEK_SET) == 0)
		write(fd, h, sizeof(h));
	fsync(fd);
}

/* ── capture thread ─────────────────────────────────────────────── */

struct wav {
	int fd;
	int tfd;
	long long frames;
	long long timing_next;
	long long t_expect;
	int rot;                         /* raw slot k holds source slot (k + rot) & 3 */
};

/* frames with any non-zero sample */
static long long live_frames(const unsigned char *buf, int n)
{
	const short *f = (const short *)buf;
	long long live = 0;

	for (int i = 0; i < n; i++) {
		int any = 0;
		for (int c = 0; c < SLOTS; c++)
			any |= f[i * SLOTS + c] != 0;
		live += any;
	}
	return live;
}

static int mic_mask_get(void);

/* raw indices that are digital zero when the frame is rotated by r */
static int silent_set(int r)
{
	int set = 0;

	for (int c = 0; c < SLOTS; c++)
		if (!(rec_mic_mask & (1 << c)))
			set |= 1 << ((c - r) & 3);
	return set;
}

/* a microphone absent from the mask sitting at raw index (c - rot) & 3
 * names the rotation. Returns 0..3, -1 when no rotation fits or two do. */
static int detect_rot(const unsigned char *buf, long long frames)
{
	long long zeros[SLOTS] = { 0, 0, 0, 0 }, live = 0;
	int silent = 0, n = 0, rot = -1;
	const short *f = (const short *)buf;

	for (long long i = 0; i < frames; i++) {
		int any = 0;
		for (int c = 0; c < SLOTS; c++)
			any |= f[i * SLOTS + c] != 0;
		if (!any)
			continue;
		live++;
		for (int c = 0; c < SLOTS; c++)
			zeros[c] += f[i * SLOTS + c] == 0;
	}
	for (int c = 0; c < SLOTS; c++)
		if (zeros[c] == live)
			silent |= 1 << c;
	for (int r = 0; r < SLOTS; r++) {
		int want = silent_set(r);

		if (want && want == silent) {
			rot = r;
			n++;
		}
	}
	return live && n == 1 ? rot : -1;
}

static void rotate_frames(unsigned char *buf, int n, int rot)
{
	short *f = (short *)buf;

	for (int i = 0; i < n; i++) {
		short c[SLOTS];
		for (int k = 0; k < SLOTS; k++)
			c[k] = f[i * SLOTS + ((k - rot) & 3)];
		memcpy(f + i * SLOTS, c, sizeof(c));
	}
}

/* n captured frames whose first frame was captured at t0: timing points,
 * then the data. -1 = the write failed. */
static int wav_put(struct wav *w, unsigned char *buf, int n, long long t0, char *why)
{
	if (w->tfd >= 0) {
		if (!w->frames)
			dprintf(w->tfd, "0 %lld\n", t0);
		else if (w->t_expect && t0 - w->t_expect > GAP_NS)
			dprintf(w->tfd, "%lld %lld\n", w->frames, t0);
		while (w->timing_next < w->frames + n) {
			dprintf(w->tfd, "%lld %lld\n", w->timing_next,
				t0 + (w->timing_next - w->frames) * NS_FRAME);
			w->timing_next += TIMING_STEP;
		}
	}
	w->t_expect = t0 + (long long)n * NS_FRAME;
	if (w->rot)
		rotate_frames(buf, n, w->rot);
	if (write(w->fd, buf, (size_t)n * FRAME_BYTES) != (ssize_t)n * FRAME_BYTES) {
		snprintf(why, 96, "wav write: %s", strerror(errno));
		return -1;
	}
	w->frames += n;
	rec_frames = w->frames;
	return 0;
}

/* The pcm is already open and prepared. Returns with the WAV sealed and
 * every fd closed; on an unplanned end `recording` is cleared and the
 * loop woken. */
static void *capture_thread(void *arg)
{
	snd_pcm_t *pcm = arg;
	struct pollfd pfd[4];
	unsigned char *buf = malloc(PERIOD * FRAME_BYTES);
	unsigned char *hold = malloc(HOLD * PERIOD * FRAME_BYTES);
	long long hold_t0[HOLD], live = 0;
	int hold_n[HOLD], held = 0, known = 0;
	struct wav w = { .fd = rec_fd, .tfd = timing_fd, .timing_next = TIMING_STEP };
	char why[96] = "";
	int npfd, rc, cut = 0;

	prctl(PR_SET_NAME, (unsigned long)"audiod-cap", 0, 0, 0);
	npfd = snd_pcm_poll_descriptors(pcm, pfd, 4);
	for (;;) {
		if (!recording)
			break;
		rc = snd_pcm_readi(pcm, buf, PERIOD);
		if (rc == -EAGAIN) {
			poll(pfd, npfd, 100);
			continue;
		}
		if (rc == -EPIPE) {          /* overrun: frames were lost */
			fprintf(stderr, "audiod: overrun\n");
			snd_pcm_prepare(pcm);
			continue;
		}
		if (rc < 0) {
			snprintf(why, sizeof(why), "alsa read: %s", snd_strerror(rc));
			cut = 1;
			break;
		}
		if (!held)
			/* the stream is open now: the mask is what the codec settled on */
			rec_mic_mask = mic_mask_get();
		snd_pcm_sframes_t avail = 0, delay = 0;
		long long ta = boottime_ns();
		if (snd_pcm_avail_delay(pcm, &avail, &delay) < 0)
			delay = 0;
		/* the last returned frame was captured `delay` frames ago */
		long long t0 = ta - (delay + rc) * NS_FRAME;

		if (known) {
			if (wav_put(&w, buf, rc, t0, why)) {
				cut = 1;
				break;
			}
			continue;
		}
		/* nothing is written until the slot layout is known */
		memcpy(hold + (long long)held * PERIOD * FRAME_BYTES, buf, (size_t)rc * FRAME_BYTES);
		hold_n[held] = rc;
		hold_t0[held] = t0;
		held++;
		live += live_frames(buf, rc);
		if (live < LIVE && held < HOLD && recording)
			continue;
		long long held_frames = 0;
		for (int k = 0; k < held; k++)
			held_frames += hold_n[k];
		int rot = detect_rot(hold, held_frames);
		if (rot < 0)
			fprintf(stderr, "audiod: WARN: slot layout unclear after %lld live frames\n", live);
		else if (rot)
			fprintf(stderr, "audiod: WARN: TDM slots rotated by %d — corrected\n", rot);
		w.rot = rot > 0 ? rot : 0;
		known = 1;
		for (int k = 0; k < held; k++) {
			if (wav_put(&w, hold + (long long)k * PERIOD * FRAME_BYTES, hold_n[k],
				    hold_t0[k], why)) {
				cut = 1;
				break;
			}
		}
		if (cut)
			break;
	}

	wav_seal(rec_fd, w.frames);
	close(rec_fd);
	if (timing_fd >= 0)
		close(timing_fd);
	snd_pcm_drop(pcm);
	snd_pcm_close(pcm);
	pthread_mutex_lock(&lock);
	rec_fd = -1;
	timing_fd = -1;
	if (cut) {
		recording = 0;
		snprintf(rec_error, sizeof(rec_error), "%s", why);
	}
	rec_dir[0] = 0;
	cap_running = 0;
	pthread_cond_broadcast(&cond);
	pthread_mutex_unlock(&lock);
	fprintf(stderr, "audiod: capture closed (%lld frames)%s%s\n", w.frames,
		cut ? " — cut: " : "", cut ? why : "");
	if (cut)
		wake_loop();
	free(buf);
	free(hold);
	return NULL;
}

/* The codec mixer control that selects the WQ record path ("Mic ENC":
 * Off = raw mics, On = ENC single channel); must be set before the PCM
 * open — the codec sends the flags byte with AUDIO_STREAM_CTL OPEN and
 * refuses changes while the record stream is open (-EBUSY). */
static int mic_enc_set(int on)
{
	snd_ctl_t *ctl = NULL;
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_info_t *info;
	snd_ctl_elem_value_t *val;
	int r;

	if ((r = snd_ctl_open(&ctl, "hw:0", 0)) < 0)
		return r;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_info_alloca(&info);
	snd_ctl_elem_value_alloca(&val);
	if ((r = snd_ctl_ascii_elem_id_parse(id, "iface=MIXER,name='Mic ENC'")) < 0)
		goto out;
	snd_ctl_elem_info_set_id(info, id);
	if ((r = snd_ctl_elem_info(ctl, info)) < 0)
		goto out;                          /* -ENOENT: the codec has no such control */
	snd_ctl_elem_value_set_id(val, id);
	if ((r = snd_ctl_ascii_value_parse(ctl, val, info, on ? "On" : "Off")) < 0)
		goto out;
	r = snd_ctl_elem_write(ctl, val);
out:
	snd_ctl_close(ctl);
	return r;
}

/* an integer control of the codec mixer (hw:0): set = 0 reads it into
 * *val, set = 1 writes *val. Errors are ALSA's: -ENOENT the codec has no
 * such control, -EOPNOTSUPP the companion firmware cannot, -EBUSY while a
 * record stream is open */
static int mixer_int(const char *name, int set, int *val)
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

/* an ALSA control error as a ubus status */
static int mixer_status(int r)
{
	return r == -EBUSY ? UBUS_STATUS_NO_DATA : UBUS_STATUS_NOT_SUPPORTED;
}

/* the codec's "Mic Mask": the microphones an open capture records */
static int mic_mask_get(void)
{
	int mask = 0x07;              /* a codec without the control: all three */

	mixer_int("Mic Mask", 0, &mask);
	return mask;
}

static int pcm_open(snd_pcm_t **out)
{
	snd_pcm_t *pcm = NULL;
	snd_pcm_hw_params_t *p;
	int r;

	if ((r = snd_pcm_open(&pcm, DEV, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK)) < 0)
		return r;
	snd_pcm_hw_params_alloca(&p);
	if ((r = snd_pcm_hw_params_any(pcm, p)) < 0 ||
	    (r = snd_pcm_hw_params_set_access(pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (r = snd_pcm_hw_params_set_format(pcm, p, SND_PCM_FORMAT_S16_LE)) < 0 ||
	    (r = snd_pcm_hw_params_set_channels(pcm, p, SLOTS)) < 0 ||
	    (r = snd_pcm_hw_params_set_rate(pcm, p, RATE, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_period_size(pcm, p, PERIOD, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_buffer_size(pcm, p, PERIOD * PERIODS)) < 0 ||
	    (r = snd_pcm_hw_params(pcm, p)) < 0) {
		snd_pcm_close(pcm);
		return r;
	}
	*out = pcm;
	return 0;
}

/* ── playback ───────────────────────────────────────────────────── */

struct play_arg {
	int fd;
	int ch;                         /* source channels: 1, 2 or 4 */
	int rate;                       /* source rate */
	long long frames;               /* source frames in the file */
};

/* A WAV header: PCM, 16 bits, any rate, 1/2/4 ch. Returns the data offset
 * (>= 0), -1 = not acceptable (why says why). */
static int wav_parse(int fd, int *ch, unsigned *rate, long long *frames, char *why)
{
	unsigned char h[12], e[64];
	unsigned rate_ = 0, bits = 0, fmt = 0;
	long long off = 12, data_len = -1, data_off = 0;

	if (read(fd, h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
		snprintf(why, 96, "not a RIFF/WAVE file");
		return -1;
	}
	while (data_len < 0) {
		if (pread(fd, e, 8, off) != 8) {
			snprintf(why, 96, "truncated WAV (no data chunk)");
			return -1;
		}
		unsigned len = e[4] | e[5] << 8 | e[6] << 16 | (unsigned)e[7] << 24;
		if (!memcmp(e, "fmt ", 4)) {
			if (pread(fd, e, 16, off + 8) != 16) {
				snprintf(why, 96, "truncated WAV (fmt chunk)");
				return -1;
			}
			fmt = e[0] | e[1] << 8;
			*ch = e[2] | e[3] << 8;
			rate_ = e[4] | e[5] << 8 | e[6] << 16 | (unsigned)e[7] << 24;
			bits = e[14] | e[15] << 8;
		} else if (!memcmp(e, "data", 4)) {
			data_len = len;
			data_off = off + 8;
		}
		off += 8 + len + (len & 1);
	}
	if (fmt != 1) {
		snprintf(why, 96, "WAV format %u is not PCM", fmt);
		return -1;
	}
	if (rate_ < 4000 || rate_ > 96000) {
		snprintf(why, 96, "%u Hz: 4 kHz to 96 kHz plays", rate_);
		return -1;
	}
	if (bits != 16) {
		snprintf(why, 96, "%u-bit: only 16-bit plays", bits);
		return -1;
	}
	if (*ch < 1 || *ch > 4) {
		snprintf(why, 96, "%d channels: 1, 2 or 4 play", *ch);
		return -1;
	}
	*rate = rate_;
	*frames = data_len / (*ch * 2);
	return (int)data_off;
}

static int play_pcm_open(snd_pcm_t **out)
{
	snd_pcm_t *pcm = NULL;
	snd_pcm_hw_params_t *p;
	int r;

	if ((r = snd_pcm_open(&pcm, DEV, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK)) < 0)
		return r;
	snd_pcm_hw_params_alloca(&p);
	if ((r = snd_pcm_hw_params_any(pcm, p)) < 0 ||
	    (r = snd_pcm_hw_params_set_access(pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (r = snd_pcm_hw_params_set_format(pcm, p, SND_PCM_FORMAT_S16_LE)) < 0 ||
	    (r = snd_pcm_hw_params_set_channels(pcm, p, SLOTS)) < 0 ||
	    (r = snd_pcm_hw_params_set_rate(pcm, p, RATE, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_period_size(pcm, p, PERIOD, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_buffer_size(pcm, p, PERIOD * PERIODS)) < 0 ||
	    (r = snd_pcm_hw_params(pcm, p)) < 0) {
		snd_pcm_close(pcm);
		return r;
	}
	*out = pcm;
	return 0;
}

/* ── playback resampler: any rate -> the pipe ─────────────────────
 * Output is 16 kHz stereo, one 4-slot frame per sample: [L R 0 0].
 * Sources above 16 kHz are low-passed (windowed-sinc FIR, 7 kHz) before
 * they are decimated, so nothing folds back into the voice band. The
 * interpolation itself is 4-point cubic (Catmull-Rom): linear would leave
 * a 1 kHz tone from an 8 kHz file at only 25 dB. The FIR needs M frames of
 * look-ahead, so the last M frames of every chunk wait for the next one
 * (hist = raw context, ring = frames the interpolator has not consumed). */
#define FIR_TAPS 31
#define FIR_M ((FIR_TAPS - 1) / 2)
#define FIR_CUTOFF 7000.0f
#define PLAY_DST_FRAMES (PLAY_SRC_FRAMES * 4 + 8)   /* 4 kHz source: the most outputs per chunk */

struct resampler {
	int ch, rate, fir;
	float step, pos;                         /* source frames per output; the next output's place in the ring */
	float last[2][2];                        /* the two frames before ring[0] (a chunk join) */
	float hist[2 * FIR_M][2];                /* raw frames the FIR still needs as context */
	float taps[FIR_TAPS];
	float ring[PLAY_SRC_FRAMES + FIR_TAPS][2];
	int count;
};

static void resampler_init(struct resampler *r, int ch, int rate)
{
	memset(r, 0, sizeof(*r));
	r->ch = ch;
	r->rate = rate;
	r->step = rate / (float)OUT_RATE;
	r->fir = rate > OUT_RATE;
	if (r->fir) {
		float fc = FIR_CUTOFF / rate, sum = 0;

		for (int k = 0; k < FIR_TAPS; k++) {
			float x = k - FIR_M;
			float w = 0.54f - 0.46f * cosf(2.0f * (float)M_PI * k / (FIR_TAPS - 1));
			float sinc = x == 0 ? 2.0f * fc : sinf(2.0f * (float)M_PI * fc * x) / ((float)M_PI * x);

			r->taps[k] = sinc * w;
			sum += r->taps[k];
		}
		for (int k = 0; k < FIR_TAPS; k++)
			r->taps[k] /= sum;
	}
}

/* source frames -> stereo: mono on both ears, stereo as is, a session's
 * 4-ch WAV as the mean of its three mics (slot 3 is empty) */
static void reduce(const unsigned char *src, int n, int ch, float out[][2])
{
	const short *s = (const short *)src;

	for (int i = 0; i < n; i++) {
		const short *f = s + i * ch;

		if (ch == 1) {
			out[i][0] = out[i][1] = f[0];
		} else if (ch == 2) {
			out[i][0] = f[0];
			out[i][1] = f[1];
		} else {
			out[i][0] = out[i][1] = (f[0] + f[1] + f[2]) / 3.0f;
		}
	}
}

static void resampler_push(struct resampler *r, float red[][2], int n)
{
	if (!r->fir) {
		memcpy(r->ring + r->count, red, (size_t)n * sizeof(r->ring[0]));
		r->count += n;
		return;
	}
	float x[2 * FIR_M + PLAY_SRC_FRAMES][2];
	int N = 2 * FIR_M + n;

	memcpy(x, r->hist, sizeof(r->hist));
	memcpy(x + 2 * FIR_M, red, (size_t)n * sizeof(x[0]));
	for (int c = FIR_M; c + FIR_M < N; c++) {        /* c: the window's centre */
		float l = 0, rr = 0;

		for (int k = 0; k < FIR_TAPS; k++) {
			l += r->taps[k] * x[c - FIR_M + k][0];
			rr += r->taps[k] * x[c - FIR_M + k][1];
		}
		r->ring[r->count][0] = l;
		r->ring[r->count][1] = rr;
		r->count++;
	}
	/* the last 2M raw frames are the next chunk's context */
	if (n >= 2 * FIR_M) {
		memcpy(r->hist, red + (n - 2 * FIR_M), sizeof(r->hist));
	} else {
		memmove(r->hist, r->hist + n, (size_t)(2 * FIR_M - n) * sizeof(r->hist[0]));
		memcpy(r->hist + (2 * FIR_M - n), red, (size_t)n * sizeof(r->hist[0]));
	}
}

/* frames the interpolator still holds: not played yet, so a pause gives
 * them back to the file together with the PCM queue */
static int resampler_pending(const struct resampler *r)
{
	return r->count - (int)floorf(r->pos) + (r->fir ? FIR_M : 0);
}

/* ring frame idx; the two frames before the ring are kept across chunks */
static const float *at(const struct resampler *r, int idx)
{
	if (idx >= 0)
		return r->ring[idx];
	return r->last[idx < -1 ? 0 : 1];
}

/* interpolate what is possible; returns 4-slot frames written */
static int resampler_out(struct resampler *r, short *dst, int dst_frames)
{
	int m = 0;

	while (r->pos < r->count - 2 && m < dst_frames) {
		int i = (int)floorf(r->pos);
		float t = r->pos - i;
		/* p0 p1 | p2 p3 around the read point; -2 and -1 reach into last[] */
		const float *p0 = at(r, i - 1);
		const float *p1 = at(r, i);
		const float *p2 = r->ring[i + 1];
		const float *p3 = r->ring[i + 2];
		float t2 = t * t, t3 = t2 * t;

		for (int c = 0; c < 2; c++) {
			float v = 0.5f * (2 * p1[c] + (p2[c] - p0[c]) * t +
					  (2 * p0[c] - 5 * p1[c] + 4 * p2[c] - p3[c]) * t2 +
					  (3 * p1[c] - p0[c] - 3 * p2[c] + p3[c]) * t3);

			dst[4 * m + c] = (short)fminf(32767.0f, fmaxf(-32768.0f, v));
		}
		dst[4 * m + 2] = 0;
		dst[4 * m + 3] = 0;
		m++;
		r->pos += r->step;
	}
	int used = (int)floorf(r->pos);

	if (used > 0) {
		if (used >= r->count)
			used = r->count - 1;
		if (used > 0) {
			r->last[0][0] = used >= 2 ? r->ring[used - 2][0] : r->last[0][0];
			r->last[0][1] = used >= 2 ? r->ring[used - 2][1] : r->last[0][1];
			r->last[1][0] = r->ring[used - 1][0];
			r->last[1][1] = r->ring[used - 1][1];
			memmove(r->ring, r->ring + used, (size_t)(r->count - used) * sizeof(r->ring[0]));
			r->count -= used;
			r->pos -= used;
		}
	}
	return m;
}

static void *play_thread(void *arg)
{
	struct play_arg a = *(struct play_arg *)arg;
	snd_pcm_t *pcm = NULL;
	struct pollfd pfd[4];
	struct resampler *rs = malloc(sizeof(*rs));
	unsigned char *src = malloc(PLAY_SRC_FRAMES * 4 * 2);
	short *dst = malloc(PLAY_DST_FRAMES * 4 * sizeof(short));
	float (*red)[2] = malloc(PLAY_SRC_FRAMES * sizeof(*red));
	char why[96] = "";
	int npfd = 0, rc, failed = 0;
	long long left = a.frames;

	prctl(PR_SET_NAME, (unsigned long)"audiod-play", 0, 0, 0);
	resampler_init(rs, a.ch, a.rate);
	rc = play_pcm_open(&pcm);
	if (rc < 0) {
		snprintf(why, sizeof(why), "alsa playback open: %s", snd_strerror(rc));
		failed = 1;
	} else {
		npfd = snd_pcm_poll_descriptors(pcm, pfd, 4);
	}
	while (!failed && left > 0 && !play_stop) {
		if (play_paused) {
			/* keep what the speaker has not played yet: the frames still
			 * queued (PCM + resampler) go back into the file, the pipe is
			 * emptied, and the thread waits here until resume (or stop) */
			snd_pcm_sframes_t avail = 0, delay = 0;
			pthread_mutex_lock(&lock);
			int hold = play_paused != 0; /* resume may have landed in between */
			if (hold)
				play_paused = 2;     /* held: status says paused */
			pthread_mutex_unlock(&lock);
			if (!hold)
				continue;
			if (snd_pcm_avail_delay(pcm, &avail, &delay) != 0 || delay < 0)
				delay = 0;
			long long back = (long long)ceil((double)delay * a.rate / OUT_RATE) + resampler_pending(rs);
			if (back > a.frames - left)
				back = a.frames - left;
			if (back > 0 && lseek(a.fd, -(off_t)(back * a.ch * 2), SEEK_CUR) >= 0) {
				left += back;
				play_pos -= delay;
				if (play_pos < 0)
					play_pos = 0;
			}
			snd_pcm_drop(pcm);
			snd_pcm_prepare(pcm);
			while (play_paused && !play_stop)
				usleep(50000);
			if (play_stop)
				break;
			resampler_init(rs, a.ch, a.rate);
		}
		int want = left > PLAY_SRC_FRAMES ? PLAY_SRC_FRAMES : (int)left;
		ssize_t got = read(a.fd, src, (size_t)want * a.ch * 2);
		if (got <= 0) {
			if (got < 0)
				snprintf(why, sizeof(why), "wav read: %s", strerror(errno));
			else
				snprintf(why, sizeof(why), "wav ended early");
			failed = 1;
			break;
		}
		int n = (int)got / (a.ch * 2);
		reduce(src, n, a.ch, red);
		resampler_push(rs, red, n);
		int frames = resampler_out(rs, dst, PLAY_DST_FRAMES);
		for (int off = 0; off < frames && !play_stop; ) {
			/* one ALSA frame = [L R 0 0] */
			rc = snd_pcm_writei(pcm, dst + off * 4, frames - off);
			if (rc == -EAGAIN) {
				poll(pfd, npfd, 100);
				continue;
			}
			if (rc == -EPIPE) {
				snd_pcm_prepare(pcm);
				continue;
			}
			if (rc < 0) {
				snprintf(why, sizeof(why), "alsa write: %s", snd_strerror(rc));
				failed = 1;
				break;
			}
			off += rc;
			play_pos += rc;
		}
		left -= n;
	}
	if (pcm) {
		if (!play_stop && !failed) {
			/* let the last period reach the speaker */
			snd_pcm_nonblock(pcm, 0);
			snd_pcm_drain(pcm);
		}
		snd_pcm_drop(pcm);
		snd_pcm_close(pcm);
		}
	close(a.fd);
	pthread_mutex_lock(&lock);
	playing = 0;
	play_paused = 0;
	play_file[0] = 0;
	play_id[0] = 0;
	if (failed)
		snprintf(play_error, sizeof(play_error), "%s", why);
	pthread_mutex_unlock(&lock);
	fprintf(stderr, "audiod: playback %s (%lld s of %.1f s)%s%s\n", play_stop ? "stopped" :
		failed ? "failed" : "done", play_pos / OUT_RATE, play_total / 10.0,
		failed ? " — " : "", failed ? why : "");
	wake_loop();                  /* publishes audio.state */
	free(src);
	free(dst);
	free(red);
	free(rs);
	free(arg);
	return NULL;
}

static int valid_id(const char *id)
{
	if (!*id || strlen(id) > SESSION_ID_MAX)
		return 0;
	for (; *id; id++)
		if (!isalnum((unsigned char)*id) && *id != '_' && *id != '-')
			return 0;
	return 1;
}

/* /mnt/UDISK/recordings/<id> and nothing deeper */
static int valid_dir(const char *d)
{
	const char *id;

	if (strncmp(d, REC_ROOT "/", REC_ROOT_LEN) || strlen(d) >= sizeof(rec_dir))
		return 0;
	id = d + REC_ROOT_LEN;
	if (!*id)
		return 0;
	for (; *id; id++)
		if (!isalnum((unsigned char)*id) && *id != '_' && *id != '-')
			return 0;
	return 1;
}

/* ── coprocessor control: /dev/wq_ctl ──────────────────────────────
 * The CTRL commands this daemon owns: the ENC (noise reduction) profile the
 * record path runs with and the built-in tones. A write {cmd, payload} is the
 * synchronous UART round trip, the read brings {result, body}; WQ result
 * codes become ubus statuses, transport failures 502. The profile lives on
 * the coprocessor (its "V881 recording" ENC scene: the HFP call scene keeps
 * the vendor defaults); SAVE_KV keeps it across reboots. */

#define WQ_CTL_DEV "/dev/wq_ctl"
#define WQ_CTRL_ALGO_SET	0x09	/* {algo_id, enable, save, 0} -> {algo_id, enable, active} */
#define WQ_CTRL_ALGO_PARAM_SET	0x10	/* {param_id, flags, value:i16} -> {param_id, preset, value:i16} */
#define WQ_CTRL_TONE_CTL	0x12	/* {action, tone_id:u16 LE, 0} -> {action, tone_id:u16 LE} */
#define WQ_CTRL_CAP_QUERY	0x14	/* -> 30 B: proto, fw, caps, heap, fault, uptime, enc, audio, bt */
#define WQ_ALGO_PARAM_PRESET	0x00
#define WQ_TONE_MAX		11

#define WQ_OK			0x00
#define WQ_ERR_PARAM		0x01
#define WQ_ERR_NOT_SUPPORT	0x02
#define WQ_ERR_BUSY		0x03
#define WQ_ERR_TIMEOUT		0x04
#define WQ_ERR_STATE		0x05

static int ctl_fd = -1;
static pthread_mutex_t ctl_lock = PTHREAD_MUTEX_INITIALIZER;

/* One synchronous CTRL exchange. body (optional, *body_len bytes) gets the
 * REPLY body; returns the WQ result code, -1 on a transport failure (errno). */
static int wq_ctl(uint8_t cmd, const void *payload, uint8_t plen, void *body,
		  uint8_t *body_len)
{
	uint8_t req[1 + 32], rep[1 + 32];
	ssize_t n;
	int rc = -1;

	pthread_mutex_lock(&ctl_lock);
	if (ctl_fd < 0)
		ctl_fd = open(WQ_CTL_DEV, O_RDWR | O_CLOEXEC);
	if (ctl_fd < 0)
		goto out;
	req[0] = cmd;
	memcpy(req + 1, payload, plen);
	if (write(ctl_fd, req, 1 + plen) < 0)
		goto out;
	n = read(ctl_fd, rep, sizeof(rep));
	if (n <= 0) {
		errno = EIO;
		goto out;
	}
	rc = rep[0];
	if (body && body_len) {
		uint8_t len = (uint8_t)(n - 1) < *body_len ? (uint8_t)(n - 1) : *body_len;
		memcpy(body, rep + 1, len);
		*body_len = len;
	}
out:
	pthread_mutex_unlock(&ctl_lock);
	return rc;
}

static int ctl_status(int rc)
{
	if (rc >= 0) {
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
	return errno == ENOENT ? UBUS_STATUS_NOT_SUPPORTED : UBUS_STATUS_CONNECTION_FAILED;
}

/* the ENC profile as the coprocessor reports it (CAP_QUERY, 30 B) */
struct enc_state {
	uint8_t preset, flags;
	uint32_t fw;
	uint32_t caps;               /* CAP_QUERY cap_mask */
};

static int enc_query(struct enc_state *st)
{
	uint8_t body[30];
	uint8_t len = sizeof(body);
	int rc = wq_ctl(WQ_CTRL_CAP_QUERY, NULL, 0, body, &len);

	if (rc != WQ_OK || len < 30)
		return rc == WQ_OK ? -1 : rc;
	st->fw = body[2] | body[3] << 8 | (uint32_t)body[4] << 16 | (uint32_t)body[5] << 24;
	st->caps = body[6] | body[7] << 8 | (uint32_t)body[8] << 16 | (uint32_t)body[9] << 24;
	st->flags = body[26];
	st->preset = body[27];
	return 0;
}

static const char *preset_name(uint8_t id)
{
	static const char *names[] = {"off", "vendor", "balanced", "custom"};
	return id < 4 ? names[id] : "unknown";
}

static const struct { const char *name; uint8_t algo, bit; } enc_modules[] = {
	{"dmnr", 1, 0}, {"agc", 2, 1}, {"aec", 3, 2},
	{"rnn", 6, 4}, {"anr", 7, 5}, {"mcra", 8, 6},
};

static void enc_add_state(const struct enc_state *st)
{
	void *m = blobmsg_open_table(&b, "modules");

	for (size_t i = 0; i < 6; i++)
		blobmsg_add_u8(&b, enc_modules[i].name, (st->flags >> enc_modules[i].bit) & 1);
	blobmsg_close_table(&b, m);
	blobmsg_add_string(&b, "preset", preset_name(st->preset));
	blobmsg_add_u32(&b, "preset_id", st->preset);
	blobmsg_add_u32(&b, "active", st->flags);
}

enum { ENC_PRESET, ENC_MODULES, ENC_SAVE, __ENC_MAX };
static const struct blobmsg_policy enc_policy[] = {
	[ENC_PRESET] = { .name = "preset", .type = BLOBMSG_TYPE_STRING },
	[ENC_MODULES] = { .name = "modules", .type = BLOBMSG_TYPE_TABLE },
	[ENC_SAVE] = { .name = "save", .type = BLOBMSG_TYPE_BOOL },
};

/* audio.enc.get: the noise-reduction profile of the ENC record path */
static int audiod_enc_get(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct enc_state st;
	int rc = enc_query(&st);

	if (rc)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	enc_add_state(&st);
	return ubus_send_reply(c, req, b.head);
}

/* audio.enc.set {preset?, modules?, save?}: a preset ("off" | "vendor" |
 * "balanced" | "factory_reset") and/or per-module switches ({dmnr, agc, aec,
 * rnn, anr, mcra}: bool); save keeps it on the coprocessor across reboots.
 * Refused (409) while a recording runs. The reply is the resulting profile. */
static int audiod_enc_set(struct ubus_context *c, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__ENC_MAX], *cur;
	struct enc_state st;
	uint8_t save = 0;
	int rc, rem, changed = 0;

	blobmsg_parse(enc_policy, __ENC_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[ENC_SAVE] && blobmsg_get_u8(tb[ENC_SAVE]))
		save = 1;
	if (!tb[ENC_PRESET] && !tb[ENC_MODULES])
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[ENC_PRESET]) {
		static const char *names[] = {"off", "vendor", "balanced", NULL, "factory_reset"};
		const char *p = blobmsg_get_string(tb[ENC_PRESET]);
		uint8_t pl[4] = {WQ_ALGO_PARAM_PRESET, save, 0, 0};
		int id = -1;

		for (int i = 0; i < 5; i++)
			if (names[i] && !strcmp(p, names[i]))
				id = i == 4 ? 0xFF : i;
		if (id < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		pl[2] = (uint8_t)id;
		rc = wq_ctl(WQ_CTRL_ALGO_PARAM_SET, pl, 4, NULL, NULL);
		if (rc != WQ_OK)
			return ctl_status(rc);
		changed = 1;
	}
	if (tb[ENC_MODULES]) {
		blobmsg_for_each_attr(cur, tb[ENC_MODULES], rem) {
			uint8_t pl[4];
			size_t i;

			for (i = 0; i < 6; i++)
				if (!strcmp(blobmsg_name(cur), enc_modules[i].name))
					break;
			if (i == 6 || blobmsg_type(cur) != BLOBMSG_TYPE_BOOL)
				return UBUS_STATUS_INVALID_ARGUMENT;
			pl[0] = enc_modules[i].algo;
			pl[1] = blobmsg_get_bool(cur) ? 1 : 0;
			pl[2] = save;
			pl[3] = 0;
			rc = wq_ctl(WQ_CTRL_ALGO_SET, pl, 4, NULL, NULL);
			if (rc != WQ_OK)
				return ctl_status(rc);
			changed = 1;
		}
	}
	if (!changed)
		return UBUS_STATUS_INVALID_ARGUMENT;
	rc = enc_query(&st);
	if (rc)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	enc_add_state(&st);
	blobmsg_add_u8(&b, "saved", save);
	return ubus_send_reply(c, req, b.head);
}

enum { TONE_ACTION, TONE_ID, __TONE_MAX };
static const struct blobmsg_policy tone_policy[] = {
	[TONE_ACTION] = { .name = "action", .type = BLOBMSG_TYPE_STRING },
	[TONE_ID] = { .name = "id", .type = BLOBMSG_TYPE_INT32 },
};

/* audio.tone {action: "play" | "stop", id?}: a built-in tone (0..11, default 0). */
static int audiod_tone(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__TONE_MAX];
	uint8_t pl[4] = {0, 0, 0, 0}, body[3];
	uint8_t len = sizeof(body);
	int id = 0, rc;
	const char *action;

	blobmsg_parse(tone_policy, __TONE_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[TONE_ACTION])
		return UBUS_STATUS_INVALID_ARGUMENT;
	action = blobmsg_get_string(tb[TONE_ACTION]);
	if (!strcmp(action, "play"))
		pl[0] = 1;
	else if (!strcmp(action, "stop"))
		pl[0] = 2;
	else
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[TONE_ID]) {
		id = (int32_t)blobmsg_get_u32(tb[TONE_ID]);
		if (id < 0 || id > WQ_TONE_MAX)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	pl[1] = (uint8_t)id;
	rc = wq_ctl(WQ_CTRL_TONE_CTL, pl, 4, body, &len);
	if (rc != WQ_OK)
		return ctl_status(rc);
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "action", pl[0] == 1 ? "play" : "stop");
	blobmsg_add_u32(&b, "id", len >= 3 ? body[1] | body[2] << 8 : (uint8_t)id);
	return ubus_send_reply(c, req, b.head);
}

/* ── playback volume ──────────────────────────────────────────────
 * Three companion streams (music, voice, tone), -96 dB up to the board's
 * cap of -12 dB; the codec's mixer controls carry VOLUME_SET / VOLUME_GET.
 * The companion keeps its volume in RAM: what was set through the API is
 * kept in AUDIO_CONF and applied again at start. */
#define VOL_MIN_DB	(-96)
#define VOL_MAX_DB	(-12)
#define VOL_STREAMS	3
#define AUDIO_CONF	"/etc/regoggles/audio.conf"
static const char *const vol_ctl[VOL_STREAMS] = {
	"Music Volume", "Voice Volume", "Tone Volume"
};
static const char *const vol_key[VOL_STREAMS] = {
	"music_db", "voice_db", "tone_db"
};
static int vol_db[VOL_STREAMS] = { VOL_MAX_DB, VOL_MAX_DB, VOL_MAX_DB };

/* the three volumes and their range */
static void volume_fields(void)
{
	for (int i = 0; i < VOL_STREAMS; i++)
		blobmsg_add_u32(&b, vol_key[i], vol_db[i]);
	blobmsg_add_u32(&b, "min_db", VOL_MIN_DB);
	blobmsg_add_u32(&b, "max_db", VOL_MAX_DB);
}

/* the same, under "volume" in the status body */
static void volume_add(void)
{
	void *t = blobmsg_open_table(&b, "volume");

	volume_fields();
	blobmsg_close_table(&b, t);
}

/* the three controls as the companion runs them now */
static int volume_read(void)
{
	for (int i = 0; i < VOL_STREAMS; i++)
		if (mixer_int(vol_ctl[i], 0, &vol_db[i]) < 0)
			return -1;
	return 0;
}

static void volume_save(void)
{
	char tmp[64];
	int fd;

	snprintf(tmp, sizeof(tmp), AUDIO_CONF ".tmp");
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return;
	for (int i = 0; i < VOL_STREAMS; i++)
		dprintf(fd, "%s=%d\n", vol_key[i], vol_db[i]);
	close(fd);
	rename(tmp, AUDIO_CONF);
}

/* what the start applies: the saved values, or nothing (the companion's
 * own defaults stand and are only read back) */
static int vol_want[VOL_STREAMS];
static int vol_from_conf;
static struct uloop_timeout vol_timer;
static int vol_tries;

static void volume_start(struct uloop_timeout *t)
{
	int v;

	(void)t;
	/* one control first: the codec answers only once the companion link is up */
	v = vol_from_conf ? vol_want[0] : 0;
	if (mixer_int(vol_ctl[0], vol_from_conf, &v) < 0) {
		if (++vol_tries < 5) {
			uloop_timeout_set(&vol_timer, 1000 << vol_tries);
			return;
		}
		fprintf(stderr, "audiod: volume not applied: the codec does not answer\n");
		return;
	}
	vol_db[0] = v;
	for (int i = 1; i < VOL_STREAMS; i++) {
		v = vol_from_conf ? vol_want[i] : 0;
		if (mixer_int(vol_ctl[i], vol_from_conf, &v) == 0)
			vol_db[i] = v;
	}
	fprintf(stderr, "audiod: volume music %d voice %d tone %d dB%s\n",
		vol_db[0], vol_db[1], vol_db[2], vol_from_conf ? " (restored)" : "");
}

static void volume_load(void)
{
	FILE *f = fopen(AUDIO_CONF, "r");
	char line[64];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		for (int i = 0; i < VOL_STREAMS; i++) {
			size_t k = strlen(vol_key[i]);
			int db;

			if (!strncmp(line, vol_key[i], k) && line[k] == '=' &&
			    sscanf(line + k + 1, "%d", &db) == 1 &&
			    db >= VOL_MIN_DB && db <= VOL_MAX_DB) {
				vol_want[i] = db;
				vol_db[i] = db;
				vol_from_conf = 1;
			}
		}
	}
	fclose(f);
}

/* ── ubus methods ───────────────────────────────────────────────── */

enum { PL_NAME, PL_ID, __PL_MAX };
static const struct blobmsg_policy play_policy[] = {
	[PL_NAME] = { .name = "name", .type = BLOBMSG_TYPE_STRING },
	[PL_ID] = { .name = "id", .type = BLOBMSG_TYPE_STRING },
};

enum { RD_DIR, RD_ENC, RD_MICS, RD_GAIN, __RD_MAX };
static const struct blobmsg_policy rec_policy[] = {
	[RD_DIR] = { .name = "dir", .type = BLOBMSG_TYPE_STRING },
	[RD_ENC] = { .name = "enc", .type = BLOBMSG_TYPE_BOOL },
	[RD_MICS] = { .name = "mics", .type = BLOBMSG_TYPE_ARRAY },
	[RD_GAIN] = { .name = "gain_db", .type = BLOBMSG_TYPE_INT32 },
};

/* "mics": the microphones of a raw recording → the codec's mic mask (a bit
 * per mic); -1 on anything but distinct ids 0..2 */
static int mics_parse(struct blob_attr *arr, int *mask)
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

static int audiod_record_start(struct ubus_context *c, struct ubus_object *obj,
			       struct ubus_request_data *req, const char *method,
			       struct blob_attr *msg)
{
	struct blob_attr *tb[__RD_MAX];
	struct timespec ts;
	snd_pcm_t *pcm = NULL;
	unsigned char h[44];
	char path[192];
	const char *dir;
	int fd = -1, tfd = -1, rc, enc;

	blobmsg_parse(rec_policy, __RD_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[RD_DIR] || !valid_dir(blobmsg_get_string(tb[RD_DIR])))
		return UBUS_STATUS_INVALID_ARGUMENT;   /* dir must be a session dir */
	dir = blobmsg_get_string(tb[RD_DIR]);
	enc = tb[RD_ENC] ? blobmsg_get_bool(tb[RD_ENC]) : 0;
	int mask = 0x07, gain = 0;   /* all three microphones, 0 dB */

	if (tb[RD_MICS] && (enc || mics_parse(tb[RD_MICS], &mask)))
		return UBUS_STATUS_INVALID_ARGUMENT;   /* ids 0..2, distinct; ENC has no selection */
	if (tb[RD_GAIN]) {
		gain = (int32_t)blobmsg_get_u32(tb[RD_GAIN]);
		if (gain < -30 || gain > 30)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	struct stat st;
	if (stat(dir, &st) || !S_ISDIR(st.st_mode))
		return UBUS_STATUS_NOT_FOUND;          /* the session dir must exist */

	pthread_mutex_lock(&lock);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_nsec += OPEN_WAIT_MS * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	while (cap_running) {          /* the previous capture is winding down */
		if (pthread_cond_timedwait(&cond, &lock, &ts) == ETIMEDOUT)
			break;
	}
	if (recording || cap_running) {
		pthread_mutex_unlock(&lock);
		return UBUS_STATUS_NO_DATA;           /* E_STATE: still recording */
	}
	pthread_mutex_unlock(&lock);

	/* after the previous capture is gone: the codec refuses the control while
	 * its record stream is open */
	rc = mic_enc_set(enc);
	if (rc < 0) {
		fprintf(stderr, "audiod: Mic ENC -> %d refused: %s\n", enc, snd_strerror(rc));
		return UBUS_STATUS_NOT_SUPPORTED;  /* E_NOT_SUPPORT: no such codec control */
	}
	/* what was asked for must be possible. The defaults may fall back to
	 * what the firmware records: the codec settles that when the stream
	 * opens and the control then tells the truth */
	if (!enc) {
		rc = mixer_int("Mic Mask", 1, &mask);
		if (rc < 0 && (tb[RD_MICS] || rc != -EOPNOTSUPP))
			return mixer_status(rc);
	}
	rc = mixer_int("Record Gain", 1, &gain);
	if (rc < 0 && (tb[RD_GAIN] || rc != -EOPNOTSUPP))
		return mixer_status(rc);
	rc = pcm_open(&pcm);
	if (rc < 0) {
		fprintf(stderr, "audiod: %s refused the open: %s\n", DEV, snd_strerror(rc));
		return UBUS_STATUS_CONNECTION_FAILED; /* E_UNAVAILABLE: WQ bridge down */
	}
	snprintf(path, sizeof(path), "%s/audio.wav", dir);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	snprintf(path, sizeof(path), "%s/audio.timing", dir);
	tfd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
	if (fd < 0 || tfd < 0) {
		fprintf(stderr, "audiod: cannot write in %s: %s\n", dir, strerror(errno));
		if (fd >= 0)
			close(fd);
		if (tfd >= 0)
			close(tfd);
		snd_pcm_close(pcm);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	wav_header(h, 0);
	write(fd, h, sizeof(h));

	pthread_mutex_lock(&lock);
	rec_fd = fd;
	timing_fd = tfd;
	rec_frames = 0;
	rec_enc = enc;
	rec_gain_db = gain;
	rec_error[0] = 0;
	snprintf(rec_dir, sizeof(rec_dir), "%s", dir);
	cap_running = 1;
	recording = 1;
	rc = pthread_create(&cap_th, NULL, capture_thread, pcm);
	if (rc) {
		cap_running = 0;
		recording = 0;
		rec_dir[0] = 0;
	}
	pthread_mutex_unlock(&lock);
	if (rc) {
		close(fd);
		close(tfd);
		snd_pcm_close(pcm);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	fprintf(stderr, "audiod: record %s (4 slots @ %d Hz)\n", dir, RATE);

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "file", "audio.wav");
	blobmsg_add_string(&b, "dir", dir);
	blobmsg_add_u32(&b, "rate", RATE);
	blobmsg_add_u32(&b, "channels", SLOTS);
	blobmsg_add_u8(&b, "enc", rec_enc);
	if (!enc) {
		void *a = blobmsg_open_array(&b, "mics");

		for (int m = 0; m < 3; m++)
			if (mask & (1 << m))
				blobmsg_add_u32(&b, "", m);
		blobmsg_close_array(&b, a);
	}
	blobmsg_add_u32(&b, "gain_db", gain);
	ubus_send_reply(c, req, b.head);
	state_publish();
	return 0;
}

static int audiod_record_stop(struct ubus_context *c, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	long long frames;
	int was;

	pthread_mutex_lock(&lock);
	was = recording;
	recording = 0;                 /* the thread seals and exits on this */
	pthread_mutex_unlock(&lock);
	if (!was)
		return UBUS_STATUS_NOT_FOUND;
	pthread_join(cap_th, NULL);
	pthread_mutex_lock(&lock);
	frames = rec_frames;
	pthread_mutex_unlock(&lock);

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "file", "audio.wav");
	blobmsg_add_u64(&b, "bytes", frames * FRAME_BYTES + 44);
	blobmsg_add_double(&b, "seconds",
			   (double)(long long)((double)frames / RATE * 100 + 0.5) / 100.0);
	ubus_send_reply(c, req, b.head);
	state_publish();
	return 0;
}

/* A music library name: a .wav file name, no path, no control characters;
 * UTF-8 letters are fine (the console sends them percent-encoded). */
static int valid_name(const char *n)
{
	size_t len = strlen(n);

	if (!len || len > MUSIC_NAME_MAX || len < 5 || strcasecmp(n + len - 4, ".wav") ||
	    !strcmp(n, "..") || !strcmp(n, "."))
		return 0;
	for (; *n; n++)
		if ((unsigned char)*n < 0x20 || (unsigned char)*n == 0x7f ||
		    *n == '/' || *n == '\\')
			return 0;
	return 1;
}

/* audio.play {name}: a file in the music library; {id}: a session's
 * audio.wav. 404 = no such file (mp4 sessions carry audio in the video);
 * 400 = not 16-bit PCM WAV or a bad name; 409 = already playing. */
static int audiod_play(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct blob_attr *tb[__PL_MAX];
	struct play_arg *a;
	struct stat st;
	char path[192], why[96] = "";
	const char *id = NULL, *name = NULL;
	int fd, ch = 0, rc;
	unsigned rate = 0;
	long long frames = 0;

	blobmsg_parse(play_policy, __PL_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[PL_NAME] && tb[PL_ID])
		return UBUS_STATUS_INVALID_ARGUMENT;   /* one of the two */
	if (tb[PL_NAME]) {
		name = blobmsg_get_string(tb[PL_NAME]);
		if (!valid_name(name))
			return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(path, sizeof(path), MUSIC_ROOT "/%s", name);
	} else if (tb[PL_ID]) {
		id = blobmsg_get_string(tb[PL_ID]);
		if (!valid_id(id))
			return UBUS_STATUS_INVALID_ARGUMENT;
		snprintf(path, sizeof(path), REC_ROOT "/%s/audio.wav", id);
	} else {
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (stat(path, &st) || !S_ISREG(st.st_mode))
		return UBUS_STATUS_NOT_FOUND;
	pthread_mutex_lock(&lock);
	int busy = playing;
	pthread_mutex_unlock(&lock);
	if (busy)
		return UBUS_STATUS_NO_DATA;           /* E_STATE: already playing */
	if ((fd = open(path, O_RDONLY)) < 0)
		return UBUS_STATUS_NOT_FOUND;
	int off = wav_parse(fd, &ch, &rate, &frames, why);
	if (off < 0 || lseek(fd, off, SEEK_SET) < 0) {
		fprintf(stderr, "audiod: %s: %s\n", path, why);
		close(fd);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}
	/* the PCM opens in the thread (accepted style): a refused open shows
	 * up as audio.status.error with the audio.state event */
	a = malloc(sizeof(*a));
	a->fd = fd;
	a->ch = ch;
	a->rate = (int)rate;
	a->frames = frames;
	pthread_mutex_lock(&lock);
	playing = 1;
	play_stop = 0;
	play_paused = 0;
	play_pos = 0;
	play_error[0] = 0;
	snprintf(play_file, sizeof(play_file), "%s", name ? name : "audio.wav");
	snprintf(play_id, sizeof(play_id), "%s", id ? id : "");
	play_total = (long long)((double)frames / rate * 10 + 0.5);
	rc = pthread_create(&play_th, NULL, play_thread, a);
	if (rc) {
		playing = 0;
		play_file[0] = 0;
		play_id[0] = 0;
	}
	pthread_mutex_unlock(&lock);
	if (rc) {
		close(fd);
		free(a);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "accepted", 1);
	blobmsg_add_string(&b, "file", name ? name : "audio.wav");
	if (id)
		blobmsg_add_string(&b, "id", id);
	blobmsg_add_double(&b, "seconds", (double)frames / rate);
	ubus_send_reply(c, req, b.head);
	state_publish();
	return 0;
}

/* seconds in a 16-bit PCM WAV from its header; 0 when unreadable */
static double wav_seconds(const char *path)
{
	unsigned char e[64];
	unsigned ch = 0, rate = 0;
	long long off = 12, data_len = -1;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return 0;
	while (data_len < 0 && pread(fd, e, 8, off) == 8) {
		unsigned len = e[4] | e[5] << 8 | e[6] << 16 | (unsigned)e[7] << 24;
		if (!memcmp(e, "fmt ", 4) && pread(fd, e, 16, off + 8) == 16) {
			ch = e[2] | e[3] << 8;
			rate = e[4] | e[5] << 8 | e[6] << 16 | (unsigned)e[7] << 24;
		} else if (!memcmp(e, "data", 4)) {
			data_len = len;
		}
		off += 8 + len + (len & 1);
	}
	close(fd);
	return ch && rate ? (double)data_len / (ch * 2) / rate : 0;
}

/* audio.list: the music library */
static int audiod_list(struct ubus_context *c, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct dirent *ent;
	DIR *d = opendir(MUSIC_ROOT);
	void *arr;
	int n = 0;
	long long used = 0;

	blob_buf_init(&b, 0);
	arr = blobmsg_open_array(&b, "music");
	if (d) {
		while ((ent = readdir(d))) {
			char path[256];
			struct stat st;
			if (!valid_name(ent->d_name))
				continue;
			snprintf(path, sizeof(path), MUSIC_ROOT "/%s", ent->d_name);
			if (stat(path, &st) || !S_ISREG(st.st_mode))
				continue;
			void *t = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "name", ent->d_name);
			blobmsg_add_u64(&b, "size", (unsigned long long)st.st_size);
			blobmsg_add_double(&b, "seconds", wav_seconds(path));
			blobmsg_close_table(&b, t);
			used += st.st_size;
			n++;
		}
		closedir(d);
	}
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "count", n);
	blobmsg_add_u64(&b, "used_bytes", used);
	blobmsg_add_string(&b, "root", MUSIC_ROOT);
	ubus_send_reply(c, req, b.head);
	return 0;
}

/* audio.delete {name}: remove a music file */
static int audiod_delete(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__PL_MAX];
	char path[192];
	const char *name;

	blobmsg_parse(play_policy, __PL_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[PL_NAME] || !valid_name(name = blobmsg_get_string(tb[PL_NAME])))
		return UBUS_STATUS_INVALID_ARGUMENT;
	snprintf(path, sizeof(path), MUSIC_ROOT "/%s", name);
	if (unlink(path) < 0)
		return errno == ENOENT ? UBUS_STATUS_NOT_FOUND : UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_string(&b, "name", name);
	ubus_send_reply(c, req, b.head);
	return 0;
}

static int audiod_play_stop(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	long long pos;

	pthread_mutex_lock(&lock);
	int was = playing;
	play_stop = 1;
	pthread_mutex_unlock(&lock);
	if (!was)
		return UBUS_STATUS_NOT_FOUND;
	pthread_join(play_th, NULL);
	pos = play_pos;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_double(&b, "seconds_played", (double)pos / OUT_RATE);
	ubus_send_reply(c, req, b.head);
	state_publish();
	return 0;
}

/* audio.play.pause: hold the position; audio.play.resume continues from
 * there. 404 = nothing is playing; resume without a pause = 409. */
static int audiod_play_pause(struct ubus_context *c, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	pthread_mutex_lock(&lock);
	int was = playing;
	if (was)
		play_paused = 1;
	pthread_mutex_unlock(&lock);
	if (!was)
		return UBUS_STATUS_NOT_FOUND;
	/* reply from the held position (the thread drops the queued frames) */
	for (int i = 0; i < 75 && play_paused == 1; i++)
		usleep(20000);
	pthread_mutex_lock(&lock);
	long long pos = play_pos;
	pthread_mutex_unlock(&lock);
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_double(&b, "seconds_played", (double)pos / OUT_RATE);
	ubus_send_reply(c, req, b.head);
	state_publish();
	return 0;
}

static int audiod_play_resume(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	pthread_mutex_lock(&lock);
	int play = playing, held = play_paused;
	if (held)
		play_paused = 0;
	pthread_mutex_unlock(&lock);
	if (!play)
		return UBUS_STATUS_NOT_FOUND;
	if (!held)
		return UBUS_STATUS_NO_DATA;         /* nothing to resume */
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(c, req, b.head);
	state_publish();
	return 0;
}

enum { VS_MUSIC, VS_VOICE, VS_TONE, __VS_MAX };
static const struct blobmsg_policy vol_policy[] = {
	[VS_MUSIC] = { .name = "music_db", .type = BLOBMSG_TYPE_INT32 },
	[VS_VOICE] = { .name = "voice_db", .type = BLOBMSG_TYPE_INT32 },
	[VS_TONE] = { .name = "tone_db", .type = BLOBMSG_TYPE_INT32 },
};

/* audio.volume.get: the three volumes as the companion reports them */
static int audiod_volume_get(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	if (volume_read())
		return UBUS_STATUS_CONNECTION_FAILED;  /* the companion did not answer */
	blob_buf_init(&b, 0);
	volume_fields();
	return ubus_send_reply(c, req, b.head);
}

/* audio.volume.set {music_db?, voice_db?, tone_db?}: at least one, each
 * -96..-12; the reply is audio.volume.get's body. Kept across restarts. */
static int audiod_volume_set(struct ubus_context *c, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct blob_attr *tb[__VS_MAX];
	int want[VOL_STREAMS], given = 0;

	blobmsg_parse(vol_policy, __VS_MAX, tb, blob_data(msg), blob_len(msg));
	memcpy(want, vol_db, sizeof(want));
	for (int i = 0; i < VOL_STREAMS; i++) {
		if (!tb[i])
			continue;
		want[i] = (int32_t)blobmsg_get_u32(tb[i]);
		if (want[i] < VOL_MIN_DB || want[i] > VOL_MAX_DB)
			return UBUS_STATUS_INVALID_ARGUMENT;
		given = 1;
	}
	if (!given)
		return UBUS_STATUS_INVALID_ARGUMENT;
	for (int i = 0; i < VOL_STREAMS; i++) {
		if (mixer_int(vol_ctl[i], 1, &want[i]) < 0)
			return UBUS_STATUS_CONNECTION_FAILED;
		vol_db[i] = want[i];
	}
	volume_save();
	blob_buf_init(&b, 0);
	volume_fields();
	return ubus_send_reply(c, req, b.head);
}

static int audiod_status(struct ubus_context *c, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct enc_state st;

	if (enc_query(&st) == 0)
		audio_caps = st.caps;
	status_fill();
	ubus_send_reply(c, req, b.head);
	return 0;
}


static const struct ubus_method audiod_methods[] = {
	UBUS_METHOD_NOARG("audio.status", audiod_status),
	UBUS_METHOD("audio.record.start", audiod_record_start, rec_policy),
	UBUS_METHOD_NOARG("audio.record.stop", audiod_record_stop),
	UBUS_METHOD("audio.play", audiod_play, play_policy),
	UBUS_METHOD_NOARG("audio.play.stop", audiod_play_stop),
	UBUS_METHOD_NOARG("audio.play.pause", audiod_play_pause),
	UBUS_METHOD_NOARG("audio.play.resume", audiod_play_resume),
	UBUS_METHOD_NOARG("audio.list", audiod_list),
	UBUS_METHOD("audio.delete", audiod_delete, play_policy),
	UBUS_METHOD_NOARG("audio.enc.get", audiod_enc_get),
	UBUS_METHOD("audio.enc.set", audiod_enc_set, enc_policy),
	UBUS_METHOD("audio.tone", audiod_tone, tone_policy),
	UBUS_METHOD_NOARG("audio.volume.get", audiod_volume_get),
	UBUS_METHOD("audio.volume.set", audiod_volume_set, vol_policy),
};

static struct ubus_object_type audiod_type =
	UBUS_OBJECT_TYPE("regoggles.audio", audiod_methods);

static struct ubus_object audiod_obj = {
	.name = "regoggles.audio",
	.type = &audiod_type,
	.methods = audiod_methods,
	.n_methods = sizeof(audiod_methods) / sizeof(audiod_methods[0]),
};

int main(void)
{
	regoggles_version_publish("regoggles-audiod");
	pthread_condattr_t ca;

	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	uloop_init();
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&cond, &ca);
	pthread_condattr_destroy(&ca);
	if (pipe(wake_fds) == 0) {
		fcntl(wake_fds[0], F_SETFL, O_NONBLOCK);
		fcntl(wake_fds[1], F_SETFL, O_NONBLOCK);
		wake_ufd.fd = wake_fds[0];
		wake_ufd.cb = wake_cb;
		uloop_fd_add(&wake_ufd, ULOOP_READ);
	}

	mkdir(MUSIC_ROOT, 0755);          /* the music library (uploads land here) */
	int tries = 0;
	do {
		ctx = ubus_connect(NULL);
		if (ctx)
			break;
		if (++tries >= 40) {
			fprintf(stderr, "audiod: ubus_connect failed\n");
			return 1;
		}
		usleep(250 * 1000);
	} while (1);
	ubus_add_uloop(ctx);
	if (ubus_add_object(ctx, &audiod_obj)) {
		fprintf(stderr, "audiod: ubus_add_object failed\n");
		return 1;
	}
	volume_load();
	vol_timer.cb = volume_start;
	uloop_timeout_set(&vol_timer, 1500);
	fprintf(stderr, "audiod: up (regoggles.audio)\n");
	uloop_run();
	ubus_free(ctx);
	uloop_done();
	return 0;
}
