/* rec_audio — the merged audio track: AAC inside the recorded MP4s.
 *
 * One ALSA capture per process (hw:0,0 is fixed at 16 kHz, 4-slot TDM,
 * S16_LE by the WQ I2S link), shared by every recorder that asked for an
 * audio track. Capture runs in its own thread into a ring stamped with
 * CLOCK_BOOTTIME; each recorder owns an AAC encoder fed from that ring.
 *
 * The MP4 muxer paces the audio track by sample count and ignores stream
 * timestamps (bench 11-26: audio PTS land on an exact 64 ms grid from the
 * file start whatever timestamps the frames carried), so sync is made by
 * construction: encoder frame 0 of a recorder starts at the capture time
 * of that recorder's first video frame (the leading <64 ms is dropped),
 * and it restarts the same way at every segment rotation. What the file
 * cannot express — clock drift, capture gaps — stays measurable through
 * <dir>/audio.timing (captured frame index ↔ boottime, a point per 10 s).
 * The vendor encoder takes stereo only: L is the left microphone
 * (slot 0) and R the right one (slot 1) of the codec's "Mic Mask" — the
 * middle one (slot 2) stays out of the MP4; without both of them L and R
 * are the lowest and the highest selected slot, with one both channels
 * carry it.
 * The full 4-slot stream is kept when a session asks for the separate
 * mode instead: <dir>/audio.wav (S16_LE 16 kHz 4 ch) from the same ring.
 *
 * Slot layout: V881 is the I2S clock master, so the receiver's frame
 * start is fixed — but the companion firmware before 2026121005 starts
 * its transmitter rotated inside the frame (bench 11-26: once in ten
 * opens the four slots arrived turned by two (fixed on the WQ side)
 * since 2026121005). The layout is therefore still verified at every
 * open before anything is consumed: the slots outside the mic mask are
 * digital silence and where that set sits names the rotation, which the
 * readers then undo. Files always hold the canonical order.
 * A capture that cannot start or dies leaves the reason in
 * <dir>/audio.error and the recorders go on video-only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <alsa/asoundlib.h>

#include <include/media/mm_comm_aenc.h>
#include <include/media/mm_comm_aio.h>
#include <include/media/mpi_aenc.h>

#include "recorder_priv.h"

#define RA_DEV         "hw:0,0"
#define RA_RATE        16000
#define RA_SLOTS       4          /* TDM slots per frame; mics in 0..2 */
#define RA_FRAME       (RA_SLOTS * 2)
#define RA_CHANS       2          /* encoder channels */
#define RA_SPF         1024       /* samples per AAC frame = one period */
#define RA_BUFFER      (RA_SPF * 16)  /* 1 s behind before frames are lost; the driver refuses more */
#define RA_RING_FRAMES (RA_RATE * 8)
#define RA_NS_FRAME    62500LL
#define RA_NS_AAC      (RA_SPF * RA_NS_FRAME)
#define RA_TIMING_STEP 160000     /* frames between audio.timing points */
#define RA_GAP_NS      20000000LL
#define RA_STAMPS      256
#define RA_FLUSH_FRAMES 12        /* silent pushes that empty the encoder */
#define RA_WARMUP       40          /* silence pushed through a new encoder */
#define RA_HOLD        16          /* periods held before the layout is given up */
#define RA_LIVE        2048        /* live frames that name the layout */

#define ralog(fmt, ...) fprintf(stderr, "rec-audio: " fmt "\n", ##__VA_ARGS__)

static struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;          /* the ring advanced / the capture ended */
	pthread_t th;
	int nusers;
	int running;                  /* capture thread started, not joined yet */
	int stop;
	int dead;                     /* no more frames will arrive */
	char error[128];
	char dir[128];
	int timing_fd;
	long long timing_next;
	unsigned char *ring;
	long long widx;               /* frames captured since start */
	struct { long long idx, ns; } stamp[RA_STAMPS];
	int nstamp;
	int ready;                    /* slot layout known, ring is public */
	int rot;                      /* raw slot k holds source slot (k + rot) & 3 */
	int silent;                   /* raw index of the all-zero slot, -1 = none */
	int mic_mask;                 /* the codec's "Mic Mask" for this capture */
	int mic_l, mic_r;             /* canonical slots of the stereo pair */
	int rec_gain;                 /* "Record Gain" this capture opened with (dB) */
	int cfg_mask, cfg_gain;       /* selection the capture was configured with */
	int failed;                   /* it died on an error (a stop is not one) */
} RA = { .timing_fd = -1, .silent = -1, .mic_mask = 0x07, .cfg_gain = INT_MIN };

static pthread_once_t RA_once = PTHREAD_ONCE_INIT;

/* the 4-slot WAV sidecar of a session (one per process) */
static struct {
	pthread_t th;
	int run;
	int fd;                    /* <dir>/audio.wav */
	long long pos;              /* next captured frame to write */
	long long frames;           /* frames written */
	long long t_expect;         /* capture time frame `pos` should have */
} RW;

static void mono_cond_init(pthread_cond_t *c)
{
	pthread_condattr_t ca;

	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(c, &ca);
	pthread_condattr_destroy(&ca);
}

static void RA_init(void)
{
	pthread_mutex_init(&RA.lock, NULL);
	mono_cond_init(&RA.cond);
}

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int ra_start_locked(const char *dir);

/* ── ring + stamps (RA.lock held) ───────────────────────────────── */

static void ra_stamp(long long idx, long long ns)
{
	if (RA.nstamp == RA_STAMPS) {
		memmove(RA.stamp, RA.stamp + RA_STAMPS / 2,
			sizeof(RA.stamp) / 2);
		RA.nstamp = RA_STAMPS / 2;
	}
	RA.stamp[RA.nstamp].idx = idx;
	RA.stamp[RA.nstamp].ns = ns;
	RA.nstamp++;
}

/* capture time of frame idx, LLONG_MIN when its stamp is gone */
static long long ra_time_of(long long idx)
{
	for (int i = RA.nstamp - 1; i >= 0; i--)
		if (RA.stamp[i].idx <= idx)
			return RA.stamp[i].ns + (idx - RA.stamp[i].idx) * RA_NS_FRAME;
	return LLONG_MIN;
}

/* the frame captured at time ns; negative = before the capture started */
static long long ra_frame_at(long long ns)
{
	if (RA.nstamp == 0)
		return LLONG_MIN;
	for (int i = RA.nstamp - 1; i >= 0; i--)
		if (RA.stamp[i].ns <= ns)
			return RA.stamp[i].idx + (ns - RA.stamp[i].ns) / RA_NS_FRAME;
	return RA.stamp[0].idx + (ns - RA.stamp[0].ns) / RA_NS_FRAME;
}

/* an integer control of the codec mixer (hw:0): set = 0 reads it into
 * *val, set = 1 writes *val (ALSA error codes, negative) */
static int ra_ctl(const char *name, int set, int *val)
{
	snd_ctl_t *ctl = NULL;
	snd_ctl_elem_id_t *eid;
	snd_ctl_elem_info_t *einfo;
	snd_ctl_elem_value_t *eval;
	char spec[64];
	int r;

	if ((r = snd_ctl_open(&ctl, "hw:0", 0)) < 0)
		return r;
	snd_ctl_elem_id_alloca(&eid);
	snd_ctl_elem_info_alloca(&einfo);
	snd_ctl_elem_value_alloca(&eval);
	snprintf(spec, sizeof(spec), "iface=MIXER,name='%s'", name);
	if ((r = snd_ctl_ascii_elem_id_parse(eid, spec)) < 0)
		goto out;
	snd_ctl_elem_info_set_id(einfo, eid);
	if ((r = snd_ctl_elem_info(ctl, einfo)) < 0)
		goto out;
	snd_ctl_elem_value_set_id(eval, eid);
	if (!set) {
		if ((r = snd_ctl_elem_read(ctl, eval)) < 0)
			goto out;
		*val = snd_ctl_elem_value_get_integer(eval, 0);
	} else {
		snd_ctl_elem_value_set_integer(eval, 0, *val);
		r = snd_ctl_elem_write(ctl, eval);
	}
out:
	snd_ctl_close(ctl);
	return r;
}

/* the codec's "Mic Mask": the microphones this capture records */
static int ra_mic_mask(void)
{
	int mask = 0x07;              /* a codec without the control: all three */

	ra_ctl("Mic Mask", 0, &mask);
	return mask;
}

/* the stereo pair of a mic mask (slot 0 left, 1 right, 2 middle): left and
 * right when both are selected, else the lowest and the highest selected */
static void ra_stereo_pair(int mask)
{
	RA.mic_l = -1;
	RA.mic_r = 0;
	for (int m = 0; m < RA_SLOTS; m++) {
		if (!(mask & (1 << m)))
			continue;
		if (RA.mic_l < 0)
			RA.mic_l = m;
		RA.mic_r = m;
	}
	if ((mask & 3) == 3) {
		RA.mic_l = 0;
		RA.mic_r = 1;
	}
}

/* raw indices that are digital zero when the frame is rotated by r
 * (a bit per raw slot); 0 when every slot carries a microphone */
static int ra_silent_set(int r)
{
	int set = 0;

	for (int c = 0; c < RA_SLOTS; c++)
		if (!(RA.mic_mask & (1 << c)))
			set |= 1 << ((c - r) & 3);
	return set;
}

/* canonical slot c of a raw ring frame (RA.lock held) */
static int ra_canon(const short *f, int c)
{
	return f[(c - RA.rot) & 3];
}

/* the stereo pair (canonical slots RA.mic_l and RA.mic_r) of frames
 * [pos, pos + RA_SPF) → interleaved stereo */
static void ra_downmix(short *dst, long long pos)
{
	const unsigned char *src = RA.ring;
	long long slot = pos % RA_RING_FRAMES;
	int left = RA_SPF;

	while (left > 0) {
		int n = left;
		if (n > RA_RING_FRAMES - slot)
			n = (int)(RA_RING_FRAMES - slot);
		const short *f = (const short *)(src + slot * RA_FRAME);
		for (int i = 0; i < n; i++) {
			dst[0] = ra_canon(f, RA.mic_l);
			dst[1] = ra_canon(f, RA.mic_r);
			dst += 2;
			f += RA_SLOTS;
		}
		slot = 0;
		left -= n;
	}
}

/* frames [pos, pos + n) of the ring → canonical 4-slot frames in dst */
static void ra_canonical(unsigned char *dst, long long pos, int n)
{
	long long slot = pos % RA_RING_FRAMES;
	int left = n;

	while (left > 0) {
		int k = left;
		if (k > RA_RING_FRAMES - slot)
			k = (int)(RA_RING_FRAMES - slot);
		const unsigned char *p = RA.ring + slot * RA_FRAME;
		for (int i = 0; i < k; i++) {
			for (int c = 0; c < RA_SLOTS; c++)
				memcpy(dst + c * 2, p + (((c - RA.rot) & 3) * 2), 2);
			dst += RA_FRAME;
			p += RA_FRAME;
		}
		slot = 0;
		left -= k;
	}
}

/* ── capture ────────────────────────────────────────────────────── */

static void ra_fail(const char *fmt, ...)
{
	char why[128], dir[128], path[192];
	va_list ap;
	int fd;

	va_start(ap, fmt);
	vsnprintf(why, sizeof(why), fmt, ap);
	va_end(ap);

	pthread_mutex_lock(&RA.lock);
	if (!RA.error[0])
		snprintf(RA.error, sizeof(RA.error), "%s", why);
	RA.failed = 1;
	dir[0] = 0;
	if (RA.dir[0] && !RA.dead)     /* the first failure owns the marker */
		snprintf(dir, sizeof(dir), "%s", RA.dir);
	RA.dead = 1;
	pthread_cond_broadcast(&RA.cond);
	pthread_mutex_unlock(&RA.lock);
	ralog("capture stopped: %s", why);

	if (dir[0]) {
		snprintf(path, sizeof(path), "%s/audio.error", dir);
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			dprintf(fd, "%s\n", why);
			close(fd);
		}
	}
}

/* RA.lock held: n frames from buf land in the ring with their stamp and
 * the timing points they cross */
static void ra_put(const unsigned char *buf, int n, long long t0)
{
	long long slot = RA.widx % RA_RING_FRAMES;
	long long from = RA.widx;
	int first = n < RA_RING_FRAMES - slot ? n : (int)(RA_RING_FRAMES - slot);

	memcpy(RA.ring + slot * RA_FRAME, buf, (size_t)first * RA_FRAME);
	if (first < n)
		memcpy(RA.ring, buf + (size_t)first * RA_FRAME, (size_t)(n - first) * RA_FRAME);
	ra_stamp(from, t0);
	RA.widx += n;
	while (RA.timing_fd >= 0 && RA.timing_next < RA.widx) {
		dprintf(RA.timing_fd, "%lld %lld\n", RA.timing_next,
			t0 + (RA.timing_next - from) * RA_NS_FRAME);
		RA.timing_next += RA_TIMING_STEP;
	}
}

/* frames with any non-zero sample */
static long long ra_live_frames(const unsigned char *buf, int n)
{
	const short *f = (const short *)buf;
	long long live = 0;

	for (int i = 0; i < n; i++) {
		int any = 0;
		for (int c = 0; c < RA_SLOTS; c++)
			any |= f[i * RA_SLOTS + c] != 0;
		live += any;
	}
	return live;
}

/* the digitally silent slots name the rotation: a microphone absent from
 * the mask sits at raw index (c - rot) & 3. Only live frames count (the
 * link opens with ~0.2 s of silence on every slot). Returns 0..3, or -1
 * when the signature is not unique. */
static int ra_detect_rot(const unsigned char *buf, long long frames)
{
	long long zeros[RA_SLOTS] = { 0, 0, 0, 0 }, live = 0;
	int silent = 0, n = 0, rot = -1;
	const short *f = (const short *)buf;

	for (long long i = 0; i < frames; i++) {
		int any = 0;
		for (int c = 0; c < RA_SLOTS; c++)
			any |= f[i * RA_SLOTS + c] != 0;
		if (!any)
			continue;
		live++;
		for (int c = 0; c < RA_SLOTS; c++)
			zeros[c] += f[i * RA_SLOTS + c] == 0;
	}
	for (int c = 0; c < RA_SLOTS; c++)
		if (zeros[c] == live)
			silent |= 1 << c;
	for (int r = 0; r < RA_SLOTS; r++) {
		int want = ra_silent_set(r);

		if (want && want == silent) {
			rot = r;
			n++;
		}
	}
	return live && n == 1 ? rot : -1;
}

/* RA.lock held: publish the held opening periods once the layout is known */
static void ra_publish_hold(unsigned char *hold, int held, const long long *t0s,
			    const int *ns)
{
	long long frames = 0;

	for (int k = 0; k < held; k++)
		frames += ns[k];
	RA.rot = 0;
	RA.silent = -1;
	int rot = ra_detect_rot(hold, frames);
	if (rot < 0) {
		ralog("WARN: slot layout unclear after %lld frames: alignment not verified",
		      frames);
	} else {
		int set = ra_silent_set(rot);

		RA.rot = rot;
		RA.silent = set ? __builtin_ctz(set) : -1;
		if (rot)
			ralog("WARN: TDM slots arrived rotated by %d — corrected (WQ TX start alignment)",
			      rot);
	}
	for (int k = 0; k < held; k++)
		ra_put(hold + (long long)k * RA_SPF * RA_FRAME, ns[k], t0s[k]);
	RA.ready = 1;
}

static int ra_hw_params(snd_pcm_t *pcm)
{
	snd_pcm_hw_params_t *p;
	int r;

	snd_pcm_hw_params_alloca(&p);
	if ((r = snd_pcm_hw_params_any(pcm, p)) < 0 ||
	    (r = snd_pcm_hw_params_set_access(pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (r = snd_pcm_hw_params_set_format(pcm, p, SND_PCM_FORMAT_S16_LE)) < 0 ||
	    (r = snd_pcm_hw_params_set_channels(pcm, p, RA_SLOTS)) < 0 ||
	    (r = snd_pcm_hw_params_set_rate(pcm, p, RA_RATE, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_period_size(pcm, p, RA_SPF, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_buffer_size(pcm, p, RA_BUFFER)) < 0)
		return r;
	return snd_pcm_hw_params(pcm, p);
}

static void *ra_capture(void *arg)
{
	snd_pcm_t *pcm = NULL;
	struct pollfd pfd[4];
	int npfd = 0, rc, logged = 0, held = 0, checked = 0;
	long long live = 0;
	int hold_n[RA_HOLD];
	long long hold_t0[RA_HOLD];
	unsigned char *buf = malloc(RA_SPF * RA_FRAME);
	unsigned char *hold = malloc(RA_HOLD * RA_SPF * RA_FRAME);

	(void)arg;
	prctl(PR_SET_NAME, (unsigned long)"rec-audio-cap", 0, 0, 0);
	/* the merged track is the raw stereo pair: force the codec's record path
	 * back to raw (a session before us may have left ENC on) */
	snd_ctl_t *ctl = NULL;
	snd_ctl_elem_id_t *eid;
	snd_ctl_elem_info_t *einfo;
	snd_ctl_elem_value_t *eval;
	if (snd_ctl_open(&ctl, "hw:0", 0) >= 0) {
		snd_ctl_elem_id_alloca(&eid);
		snd_ctl_elem_info_alloca(&einfo);
		snd_ctl_elem_value_alloca(&eval);
		if (snd_ctl_ascii_elem_id_parse(eid, "iface=MIXER,name='Mic ENC'") >= 0) {
			snd_ctl_elem_info_set_id(einfo, eid);
			snd_ctl_elem_value_set_id(eval, eid);
			if (snd_ctl_elem_info(ctl, einfo) >= 0 &&
			    snd_ctl_ascii_value_parse(ctl, eval, einfo, "Off") >= 0)
				snd_ctl_elem_write(ctl, eval);
		}
		snd_ctl_close(ctl);
	}
	/* this capture's selection is the configured one or the defaults, never
	 * what an earlier recording (audiod's too) left in the codec */
	RA.mic_mask = RA.cfg_mask > 0 ? RA.cfg_mask : 0x07;
	RA.rec_gain = RA.cfg_gain == INT_MIN ? 0 : RA.cfg_gain;
	ra_ctl("Mic Mask", 1, &RA.mic_mask);
	ra_ctl("Record Gain", 1, &RA.rec_gain);
	RA.mic_mask = ra_mic_mask();       /* the codec settles what the firmware can */
	ra_stereo_pair(RA.mic_mask);
	ra_ctl("Record Gain", 0, &RA.rec_gain);
	rc = snd_pcm_open(&pcm, RA_DEV, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
	if (rc >= 0)
		rc = ra_hw_params(pcm);
	if (rc >= 0)
		rc = snd_pcm_prepare(pcm);
	if (rc < 0) {
		ra_fail("alsa open %s: %s", RA_DEV, snd_strerror(rc));
		goto out;
	}
	npfd = snd_pcm_poll_descriptors(pcm, pfd, 4);
	ralog("capture open: %d slots @ %d Hz, period %d frames, mics 0x%x gain %d dB: L = slot %d, R = slot %d",
	      RA_SLOTS, RA_RATE, RA_SPF, RA.mic_mask, RA.rec_gain, RA.mic_l, RA.mic_r);

	for (;;) {
		pthread_mutex_lock(&RA.lock);
		int stop = RA.stop || RA.dead;
		pthread_mutex_unlock(&RA.lock);
		if (stop)
			break;
		rc = snd_pcm_readi(pcm, buf, RA_SPF);
		if (rc == -EAGAIN) {
			poll(pfd, npfd, 100);
			continue;
		}
		if (rc == -EPIPE) {          /* overrun: frames were lost */
			ralog("overrun");
			snd_pcm_prepare(pcm);
			continue;
		}
		if (rc < 0) {
			ra_fail("alsa read: %s", snd_strerror(rc));
			break;
		}
		snd_pcm_sframes_t avail = 0, delay = 0;
		long long ta = now_ns();
		if (snd_pcm_avail_delay(pcm, &avail, &delay) < 0)
			delay = 0;
		/* the last returned frame was captured `delay` frames ago */
		long long t0 = ta - (delay + rc) * RA_NS_FRAME;

		pthread_mutex_lock(&RA.lock);
		if (!RA.ready) {
			/* nothing is readable until the slot layout is known: the
			 * opening periods wait for RA_LIVE frames of signal */
			if (hold && held < RA_HOLD) {
				memcpy(hold + (long long)held * RA_SPF * RA_FRAME, buf,
				       (size_t)rc * RA_FRAME);
				hold_n[held] = rc;
				hold_t0[held] = t0;
				held++;
				live += ra_live_frames(buf, rc);
				if (live < RA_LIVE && held < RA_HOLD) {
					pthread_mutex_unlock(&RA.lock);
					continue;
				}
			}
			ra_publish_hold(hold, held, hold_t0, hold_n);
		} else {
			ra_put(buf, rc, t0);
			/* the silent slot must stay silent: a layout that changes
			 * mid-stream would be visible here */
			if (RA.silent >= 0 && ++checked % 156 == 0) {
				const short *f = (const short *)buf;
				int live = 0;
				for (int i = 0; i < rc && !live; i++)
					live = f[i * RA_SLOTS + RA.silent] != 0;
				if (live) {
					ralog("WARN: slot layout changed mid-stream — audio may be misassigned");
					RA.silent = -1;
				}
			}
		}
		pthread_cond_broadcast(&RA.cond);
		pthread_mutex_unlock(&RA.lock);

		if (logged++ < 3)
			ralog("period %d: %d frames, read+%lld ms, avail %ld, delay %ld",
			      logged, rc, (ta - t0) / 1000000, (long)avail, (long)delay);
	}
out:
	pthread_mutex_lock(&RA.lock);
	if (!RA.ready && held)
		ra_publish_hold(hold, held, hold_t0, hold_n);
	RA.dead = 1;
	pthread_cond_broadcast(&RA.cond);
	pthread_mutex_unlock(&RA.lock);
	if (pcm)
		snd_pcm_close(pcm);
	free(buf);
	free(hold);
	return NULL;
}

/* ── per-recorder encoder ───────────────────────────────────────── */

static int ra_enc_create(int *aenc)
{
	AENC_CHN_ATTR_S aa;
	MPPCallbackInfo acb;

	memset(&aa, 0, sizeof(aa));
	aa.AeAttr.Type = PT_AAC;
	aa.AeAttr.channels = RA_CHANS;
	aa.AeAttr.bitsPerSample = 16;
	aa.AeAttr.sampleRate = RA_RATE;
	aa.AeAttr.bitRate = 128000;
	aa.AeAttr.attachAACHeader = 0;              /* the muxer adds it */
	*aenc = -1;
	for (int ch = 0; ch < 4; ch++) {
		if (AW_MPI_AENC_CreateChn(ch, &aa) == SUCCESS) {
			*aenc = ch;
			break;
		}
	}
	if (*aenc < 0)
		return -1;
	/* RegisterCallback before StartRecvPcm: the component signals its
	 * command-completion semaphore through the registered callback hook;
	 * without it the Idle→Executing transition never lands and every
	 * SendFrame returns a state error (bench 11-26: 0xa017800f) */
	memset(&acb, 0, sizeof(acb));
	AW_MPI_AENC_RegisterCallback(*aenc, &acb);
	AW_MPI_AENC_StartRecvPcm(*aenc);
	return 0;
}

static void ra_enc_destroy(int aenc)
{
	AW_MPI_AENC_StopRecvPcm(aenc);
	AW_MPI_AENC_DestroyChn(aenc);
}

/* What is inside the encoder, in order: every frame pushed is real
 * (recorded audio) or silence (flush, warm-up), and the encoder outputs
 * its inputs in the same order a few frames later. */
#define RA_ENC_Q 256

struct ra_enc {
	int chn;
	unsigned char real[RA_ENC_Q];
	int head, count, nreal;
};

static void ra_push(struct recorder *r, struct ra_enc *enc, unsigned seq,
		    long long ts_ns, const short *pcm, int real)
{
	AUDIO_FRAME_S f;
	ERRORTYPE e;

	if (enc->count >= RA_ENC_Q)
		return;
	memset(&f, 0, sizeof(f));
	f.mBitwidth = AUDIO_BIT_WIDTH_16;
	f.mSoundmode = AUDIO_SOUND_MODE_STEREO;
	f.mpAddr = (void *)pcm;
	f.mLen = RA_CHANS * 2 * RA_SPF;          /* interleaved total bytes */
	f.nBufSize = f.mLen;
	f.mSamplerate = RA_RATE;
	f.mTimeStamp = ts_ns / 1000;
	f.mSeq = seq;
	e = AW_MPI_AENC_SendFrame(enc->chn, &f, NULL);
	if (e != SUCCESS) {
		if (seq % 64 == 1)
			ralog("cam%d: AENC_SendFrame ret=0x%x", r ? r->cam : -1, e);
		return;
	}
	enc->real[(enc->head + enc->count++) % RA_ENC_Q] = (unsigned char)real;
	enc->nreal += real;
}

/* encoded frames waiting in the encoder → the mux of `epoch` when they
 * are real; wait_ms is spent on the first query only */
static void ra_pump(struct recorder *r, struct ra_enc *enc, int epoch, int wait_ms)
{
	AUDIO_STREAM_S st;

	while (AW_MPI_AENC_GetStream(enc->chn, &st, wait_ms) == SUCCESS) {
		int real;
		wait_ms = 0;
		if (!enc->count) {          /* nothing of ours: the channel was reset */
			AW_MPI_AENC_ReleaseStream(enc->chn, &st);
			continue;
		}
		real = enc->real[enc->head];
		enc->head = (enc->head + 1) % RA_ENC_Q;
		enc->count--;
		enc->nreal -= real;
		if (real) {
			pthread_mutex_lock(&r->lock);
			if (r->audio_epoch == epoch && r->active && r->mux_chn >= 0) {
				/* into the recorder's writer queue: the muxer's file
				 * writes never run on this thread either */
				if (recorder_queue_audio(r, &st, epoch) != 0)
					ralog("cam%d: audio frame dropped at the writer queue", r->cam);
			}
			pthread_mutex_unlock(&r->lock);
		}
		AW_MPI_AENC_ReleaseStream(enc->chn, &st);
	}
}

/* Wait for frames [pos, pos + n) in the ring; *t_have = the capture time
 * of frame pos. 1 = ready, 0 = the recorder rotated or stopped, -1 = the
 * capture is gone. */
static int ra_wait(struct recorder *r, int epoch, long long pos, int n,
		   long long *t_have)
{
	pthread_mutex_lock(&RA.lock);
	for (;;) {
		if (RA.widx >= pos + n && ra_time_of(pos) != LLONG_MIN) {
			if (RA.widx - pos >= RA_RING_FRAMES) {
				/* this encoder fell behind the ring: its audio is gone */
				pthread_mutex_unlock(&RA.lock);
				ralog("cam%d: encoder %d s behind — audio dropped", r->cam,
				      RA_RING_FRAMES / RA_RATE);
				return -1;
			}
			*t_have = ra_time_of(pos);
			pthread_mutex_unlock(&RA.lock);
			return 1;
		}
		if (RA.dead) {
			pthread_mutex_unlock(&RA.lock);
			return -1;
		}
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		ts.tv_nsec += 100 * 1000000;
		if (ts.tv_nsec >= 1000000000) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000;
		}
		pthread_cond_timedwait(&RA.cond, &RA.lock, &ts);
		pthread_mutex_unlock(&RA.lock);
		pthread_mutex_lock(&r->lock);
		int moved = !r->audio_run || r->audio_flush ||
			   r->audio_epoch != epoch || !r->active;
		pthread_mutex_unlock(&r->lock);
		if (moved)
			return 0;
		pthread_mutex_lock(&RA.lock);
	}
}

/* Where encoder frame 0 starts for an anchor: *pos = the first captured
 * frame encoded, *lead = silent frames standing in for audio captured
 * before the capture was up. 1 = ready, 0 = rotated/stopped, -1 = the
 * capture is gone. */
static int ra_align(struct recorder *r, int epoch, long long anchor,
		    long long *pos, int *lead)
{
	pthread_mutex_lock(&RA.lock);
	while (RA.nstamp == 0) {
		if (RA.dead) {
			pthread_mutex_unlock(&RA.lock);
			return -1;
		}
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		ts.tv_nsec += 100 * 1000000;
		if (ts.tv_nsec >= 1000000000) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000;
		}
		pthread_cond_timedwait(&RA.cond, &RA.lock, &ts);
		pthread_mutex_unlock(&RA.lock);
		pthread_mutex_lock(&r->lock);
		int moved = !r->audio_run || r->audio_flush ||
			   r->audio_epoch != epoch || !r->active;
		pthread_mutex_unlock(&r->lock);
		if (moved)
			return 0;
		pthread_mutex_lock(&RA.lock);
	}
	long long at = ra_frame_at(anchor);
	pthread_mutex_unlock(&RA.lock);
	*lead = at < 0 ? (int)((-at + RA_SPF - 1) / RA_SPF) : 0;
	*pos = at + (long long)*lead * RA_SPF;
	return 1;
}

/* Encode from the capture time `anchor` until the recorder rotates or
 * stops. *held = frames still inside the encoder, *t_next = the capture
 * time the frame after the last one sent starts at.
 * 0 = rotated/stopping, -1 = the capture is gone. */
static int ra_session(struct recorder *r, struct ra_enc *enc, int epoch,
		      long long anchor, unsigned *seq, short *pcm, short *sil,
		      long long *t_next)
{
	long long pos, t_frame, have;
	int lead, rc, nfr = 0;

	*t_next = anchor;
	rc = ra_align(r, epoch, anchor, &pos, &lead);
	if (rc <= 0)
		return rc;
	if (lead)
		ralog("cam%d: first frame %lld ms before the capture — %d silent frames",
		      r->cam, (long long)lead * RA_NS_AAC / 1000000, lead);
	t_frame = anchor;
	for (int k = 0; k < lead; k++) {
		ra_push(r, enc, (*seq)++, t_frame + k * RA_NS_AAC, sil, 1);
		ra_pump(r, enc, epoch, 0);
	}
	t_frame += (long long)lead * RA_NS_AAC;

	for (;;) {
		rc = ra_wait(r, epoch, pos, RA_SPF, &have);
		if (rc <= 0) {
			*t_next = t_frame;
			return rc;
		}
		if (have - t_frame > RA_GAP_NS) {
			/* silence only for whole frames: a gap under half a frame is
			 * the stamp jitter after a real one and needs no line */
			int n = (int)((have - t_frame + RA_NS_AAC / 2) / RA_NS_AAC);
			if (n > 0)
				ralog("cam%d: %lld ms capture gap — %d silent frames",
				      r->cam, (have - t_frame) / 1000000, n);
			for (int k = 0; k < n; k++) {
				ra_push(r, enc, (*seq)++, t_frame + k * RA_NS_AAC, sil, 1);
				ra_pump(r, enc, epoch, 0);
			}
			t_frame += (long long)n * RA_NS_AAC;
		}
		pthread_mutex_lock(&RA.lock);
		ra_downmix(pcm, pos);
		pthread_mutex_unlock(&RA.lock);
		ra_push(r, enc, (*seq)++, t_frame, pcm, 1);
		ra_pump(r, enc, epoch, 0);
		pos += RA_SPF;
		t_frame += RA_NS_AAC;
		*t_next = t_frame;
		if (++nfr % 156 == 1)
			ralog("cam%d: audio frame %d, capture +%lld ms",
			      r->cam, nfr, (have - anchor) / 1000000);
	}
}

/* The encoder keeps a few frames in flight; before its mux goes away
 * (segment rotation, stop) silent frames push them out. The silence is
 * marked as such, so what it pushes out afterwards is dropped and the
 * encoder itself stays for the next segment. */
static void ra_flush(struct recorder *r, struct ra_enc *enc, int epoch, unsigned *seq,
		     long long t_frame, short *sil)
{
	for (int k = 0; k < RA_FLUSH_FRAMES && enc->nreal > 0; k++) {
		ra_push(r, enc, (*seq)++, t_frame, sil, 0);
		ra_pump(r, enc, epoch, 40);
		t_frame += RA_NS_AAC;
	}
}

/* ── encoder pool ──────────────────────────────────────────────── */
/* Creating a channel stalls the board for ~0.5 s. Channels are made
 * before the pipelines when the process starts recording, kept
 * for the process lifetime and handed to recorders as needed; created
 * on first use otherwise. */
#define RA_MAX_ENC 2

static int ra_pool[RA_MAX_ENC];
static pthread_mutex_t ra_pool_lock = PTHREAD_MUTEX_INITIALIZER;

/* a new channel is driven with silence until it delivers: the component
 * only starts producing after a backlog */
static int ra_enc_warm(int chn, short *sil)
{
	struct ra_enc enc = { .chn = chn };
	long long t0 = now_ns();
	int pushed = 0, rc = -1;

	while (pushed < RA_WARMUP && now_ns() - t0 < 1500000000LL) {
		ra_push(NULL, &enc, pushed + 1, 0, sil, 0);
		pushed++;
		ra_pump(NULL, &enc, -1, 20);
	}
	while (enc.count > 8 && now_ns() - t0 < 1500000000LL)
		ra_pump(NULL, &enc, -1, 50);
	rc = enc.count > 8 ? -1 : 0;
	ralog("aenc %d: %d pushed, %d back in %lld ms", chn, pushed,
	      pushed - enc.count, (now_ns() - t0) / 1000000);
	return rc;
}

static int ra_take_enc(short *sil)
{
	int chn = -1;

	pthread_mutex_lock(&ra_pool_lock);
	for (int i = 0; i < RA_MAX_ENC && chn < 0; i++)
		if (ra_pool[i] >= 0) {
			chn = ra_pool[i];
			ra_pool[i] = -1;
		}
	pthread_mutex_unlock(&ra_pool_lock);
	if (chn < 0) {
		ra_enc_create(&chn);
		if (chn >= 0)
			ra_enc_warm(chn, sil);
	}
	return chn;
}

static void ra_give_enc(int chn)
{
	pthread_mutex_lock(&ra_pool_lock);
	for (int i = 0; i < RA_MAX_ENC; i++)
		if (ra_pool[i] < 0) {
			ra_pool[i] = chn;
			break;
		}
	pthread_mutex_unlock(&ra_pool_lock);
}

/* n warmed-up encoders before any pipeline exists */
int rec_audio_encoders(int n)
{
	short *sil = calloc(1, RA_CHANS * 2 * RA_SPF);

	if (!sil)
		return -1;
	if (n > RA_MAX_ENC)
		n = RA_MAX_ENC;
	for (int i = 0; i < RA_MAX_ENC; i++)
		ra_pool[i] = -1;
	for (int i = 0; i < n; i++) {
		int chn = -1;

		if (ra_enc_create(&chn) == 0 && ra_enc_warm(chn, sil) == 0) {
			pthread_mutex_lock(&ra_pool_lock);
			ra_pool[i] = chn;
			pthread_mutex_unlock(&ra_pool_lock);
		} else if (chn >= 0) {
			ra_enc_destroy(chn);
		}
	}
	free(sil);
	return 0;
}

static void *ra_feed(void *arg)
{
	struct recorder *r = arg;
	struct ra_enc enc = { .chn = -1 };
	int epoch = -1, locked = 1, alive = 1;
	unsigned seq = 0;
	long long t_next = 0;
	short *pcm = malloc(RA_CHANS * 2 * RA_SPF);
	short *sil = calloc(1, RA_CHANS * 2 * RA_SPF);

	if (!pcm || !sil) {
		free(pcm);
		free(sil);
		return NULL;
	}
	prctl(PR_SET_NAME, (unsigned long)"rec-aenc", 0, 0, 0);
	/* One encoder per recorder, created and warmed up before the first
	 * frame: its creation stalls the board for ~0.5 s and, done at the
	 * first anchor, broke the first seconds of video (bench 11-26) */
	enc.chn = ra_take_enc(sil);
	pthread_mutex_lock(&r->lock);
	r->audio_enc_ok = enc.chn >= 0 ? 1 : -1;
	if (enc.chn < 0) {
		ralog("cam%d: no AENC channel — video only", r->cam);
		alive = 0;
	}
	pthread_cond_broadcast(&r->audio_cond);
	while (alive) {
		while (r->audio_run &&
		       (!r->audio_has_anchor || r->audio_epoch == epoch || !r->active))
			pthread_cond_wait(&r->audio_cond, &r->lock);
		if (!r->audio_run)
			break;
		epoch = r->audio_epoch;
		long long anchor = r->audio_anchor_ns;
		pthread_mutex_unlock(&r->lock);
		locked = 0;

		if (ra_session(r, &enc, epoch, anchor, &seq, pcm, sil, &t_next) < 0)
			alive = 0;
		else {
			pthread_mutex_lock(&r->lock);
			locked = 1;
			if (r->audio_flush) {    /* rotation: finish the old segment */
				pthread_mutex_unlock(&r->lock);
				ra_flush(r, &enc, epoch, &seq, t_next, sil);
				pthread_mutex_lock(&r->lock);
				r->audio_flush = 0;
				pthread_cond_broadcast(&r->audio_cond);
			}
		}
	}
	if (locked)
		pthread_mutex_unlock(&r->lock);
	if (enc.chn >= 0) {
		ra_flush(r, &enc, epoch, &seq, t_next, sil);
		ra_give_enc(enc.chn);
	}
	pthread_mutex_lock(&r->lock);
	if (!alive)
		r->audio_gone = 1;
	pthread_cond_broadcast(&r->audio_cond);
	pthread_mutex_unlock(&r->lock);
	free(pcm);
	free(sil);
	return NULL;
}

/* ── 4-slot WAV sidecar (the session's "separate" audio mode) ────── */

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
	unsigned frame = RA_SLOTS * 2;

	memcpy(h, "RIFF", 4); put32(h + 4, 36 + data_len);
	memcpy(h + 8, "WAVEfmt ", 8);
	put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, RA_SLOTS);
	put32(h + 24, RA_RATE); put32(h + 28, RA_RATE * frame);
	put16(h + 32, frame); put16(h + 34, 16);
	memcpy(h + 36, "data", 4); put32(h + 40, data_len);
}

/* every captured frame of the ring lands in audio.wav, verbatim */
static void *ra_wav(void *arg)
{
	unsigned char *buf = malloc(RA_SPF * RA_FRAME);

	(void)arg;
	prctl(PR_SET_NAME, (unsigned long)"rec-audio-wav", 0, 0, 0);
	for (;;) {
		pthread_mutex_lock(&RA.lock);
		while (RW.run && !RA.dead && RA.widx < RW.pos + RA_SPF) {
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			ts.tv_nsec += 100 * 1000000;
			if (ts.tv_nsec >= 1000000000) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000;
			}
			pthread_cond_timedwait(&RA.cond, &RA.lock, &ts);
		}
		if (!RW.run) {
			pthread_mutex_unlock(&RA.lock);
			break;
		}
		if (RW.pos < 0) {               /* opened before the layout was known */
			if (!RA.ready && !RA.dead) {
				pthread_mutex_unlock(&RA.lock);
				usleep(20000);
				continue;
			}
			/* the held opening frames are this file's first frames; the
			 * first timing point was written with them */
			RW.pos = 0;
			RA.timing_next = ((long long)RA.widx + RA_TIMING_STEP - 1) / RA_TIMING_STEP * RA_TIMING_STEP;
			pthread_mutex_unlock(&RA.lock);
			continue;
		}
		if (RA.dead && RA.widx <= RW.pos) {
			pthread_mutex_unlock(&RA.lock);
			break;
		}
		int n = RA.widx - RW.pos > RA_SPF ? RA_SPF : (int)(RA.widx - RW.pos);
		long long have = ra_time_of(RW.pos);
		if (have == LLONG_MIN) {        /* fell behind the stamps: skip */
			have = RA.stamp[0].ns;
			n = 0;
			RW.pos = RA.stamp[0].idx;
		}
		if (RW.t_expect && have - RW.t_expect > RA_GAP_NS) {
			/* a capture gap: mark it exactly on the timing file */
			if (RA.timing_fd >= 0)
				dprintf(RA.timing_fd, "%lld %lld\n", RW.pos, have);
			ralog("wav: %lld ms capture gap", (have - RW.t_expect) / 1000000);
		}
		RW.t_expect = have + (long long)n * RA_NS_FRAME;
		if (n > 0)
			ra_canonical(buf, RW.pos, n);
		pthread_mutex_unlock(&RA.lock);
		if (n > 0) {
			if (write(RW.fd, buf, (size_t)n * RA_FRAME) != (ssize_t)n * RA_FRAME) {
				ralog("wav: write failed: %s", strerror(errno));
				break;
			}
			RW.frames += n;
			RW.pos += n;
		}
	}
	free(buf);
	return NULL;
}

/* one fewer user of the capture; the last one stops it */
static void ra_release(void)
{
	int last, running;

	pthread_mutex_lock(&RA.lock);
	last = --RA.nusers == 0;
	running = RA.running;
	if (last)
		RA.stop = 1;
	pthread_cond_broadcast(&RA.cond);
	pthread_mutex_unlock(&RA.lock);
	if (last && running) {
		pthread_join(RA.th, NULL);
		pthread_mutex_lock(&RA.lock);
		RA.running = 0;
		/* a capture that ran to its stop can start again; one that died
		 * on an error stays closed for this process */
		if (!RA.failed)
			RA.dead = 0;
		if (RA.timing_fd >= 0) {
			close(RA.timing_fd);
			RA.timing_fd = -1;
		}
		free(RA.ring);
		RA.ring = NULL;
		pthread_mutex_unlock(&RA.lock);
		ralog("capture closed");
	}
}

/* The codec selection of the next capture: mics = the "Mic Mask" (a bit
 * per mic, 0 = all three), gain = "Record Gain" in dB (INT_MIN = 0 dB). A
 * capture that already runs takes a different selection only when no
 * recorder uses it: it is stopped and the next open starts it over.
 * 0 = in place, -1 the codec refused (the firmware cannot, or a recording
 * owns the stream). */
int rec_audio_configure(int mics, int gain)
{
	int restart = 0, asked_mics = mics > 0, asked_gain = gain != INT_MIN;
	int rc;

	if (mics <= 0)
		mics = 0x07;
	if (gain == INT_MIN)
		gain = 0;
	pthread_mutex_lock(&RA.lock);
	if (RA.running) {
		if (RA.nusers + RW.run > 0) {
			pthread_mutex_unlock(&RA.lock);
			return 0;           /* the running recording keeps its selection */
		}
		restart = RA.cfg_mask != mics || RA.cfg_gain != gain;
	}
	pthread_mutex_unlock(&RA.lock);
	if (restart)
		rec_audio_capture_stop();

	/* what was asked for must be possible; the defaults may fall back to
	 * what the firmware records */
	rc = ra_ctl("Mic Mask", 1, &mics);
	if (rc < 0 && (asked_mics || rc != -EOPNOTSUPP))
		return -1;
	rc = ra_ctl("Record Gain", 1, &gain);
	if (rc < 0 && (asked_gain || rc != -EOPNOTSUPP))
		return -1;
	pthread_mutex_lock(&RA.lock);
	RA.cfg_mask = mics;
	RA.cfg_gain = gain;
	pthread_mutex_unlock(&RA.lock);
	return 0;
}

/* Stop a capture no recorder uses, so that the next open can bring it
 * back on another microphone selection. */
void rec_audio_capture_stop(void)
{
	pthread_mutex_lock(&RA.lock);
	if (!RA.running) {
		pthread_mutex_unlock(&RA.lock);
		return;
	}
	RA.stop = 1;
	pthread_cond_broadcast(&RA.cond);
	pthread_mutex_unlock(&RA.lock);
	pthread_join(RA.th, NULL);
	pthread_mutex_lock(&RA.lock);
	RA.running = 0;
	RA.ready = 0;
	RA.dead = 0;
	RA.error[0] = 0;
	if (RA.timing_fd >= 0) {
		close(RA.timing_fd);
		RA.timing_fd = -1;
	}
	free(RA.ring);
	RA.ring = NULL;
	pthread_mutex_unlock(&RA.lock);
	ralog("capture stopped: new microphone selection");
}

int rec_audio_wav_open(const char *dir)
{
	char path[192];
	unsigned char h[44];
	int failed = 0;

	pthread_once(&RA_once, RA_init);
	pthread_mutex_lock(&RA.lock);
	if (RW.run || RA.dead) {
		pthread_mutex_unlock(&RA.lock);
		return -1;
	}
	RA.nusers++;
	if (!RA.running && ra_start_locked(dir)) {
		RA.nusers--;
		pthread_mutex_unlock(&RA.lock);
		return -1;
	}
	/* the timing file belongs to this WAV from here: its first line is
	 * the first frame of the file (the capture may have been running) */
	if (RA.timing_fd >= 0)
		close(RA.timing_fd);
	RW.frames = 0;
	RW.t_expect = 0;
	pthread_mutex_unlock(&RA.lock);
	snprintf(path, sizeof(path), "%s/audio.timing", dir);
	RA.timing_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
	if (RA.timing_fd < 0)
		ralog("cannot write %s: %s", path, strerror(errno));
	pthread_mutex_lock(&RA.lock);
	if (RA.ready) {
		RW.pos = RA.widx;          /* the file starts now, not at pre-arm */
		RA.timing_next = ((RW.pos + RA_TIMING_STEP - 1) / RA_TIMING_STEP) * RA_TIMING_STEP;
		if (RA.timing_fd >= 0)
			dprintf(RA.timing_fd, "%lld %lld\n", RW.pos, ra_time_of(RW.pos));
	} else {
		RW.pos = -1;               /* the sink starts once the layout is known */
	}
	pthread_mutex_unlock(&RA.lock);

	snprintf(path, sizeof(path), "%s/audio.wav", dir);
	RW.fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (RW.fd >= 0) {
		wav_header(h, 0);
		if (write(RW.fd, h, sizeof(h)) != sizeof(h))
			failed = 1;
	} else {
		failed = 1;
	}
	if (failed)
		ralog("wav: cannot write %s: %s", path, strerror(errno));
	pthread_mutex_lock(&RA.lock);
	if (!failed)
		RW.run = 1;
	pthread_mutex_unlock(&RA.lock);
	if (failed) {
		if (RW.fd >= 0)
			close(RW.fd);
		RW.fd = -1;
		ra_release();
		return -1;
	}
	if (pthread_create(&RW.th, NULL, ra_wav, NULL)) {
		RW.run = 0;
		close(RW.fd);
		RW.fd = -1;
		ra_release();
		return -1;
	}
	ralog("wav open: %s (4 slots @ %d Hz)", path, RA_RATE);
	return 0;
}

/* Seal the WAV (header lengths, fsync). Returns the PCM byte count. */
long long rec_audio_wav_close(void)
{
	unsigned char h[44];
	long long bytes;

	pthread_mutex_lock(&RA.lock);
	if (!RW.run) {
		pthread_mutex_unlock(&RA.lock);
		return 0;
	}
	RW.run = 0;
	pthread_cond_broadcast(&RA.cond);
	pthread_mutex_unlock(&RA.lock);
	pthread_join(RW.th, NULL);
	bytes = RW.frames * RA_FRAME;
	wav_header(h, bytes > 0xffffffffLL ? 0xffffffffu : (unsigned int)bytes);
	if (lseek(RW.fd, 0, SEEK_SET) == 0)
		write(RW.fd, h, sizeof(h));
	fsync(RW.fd);
	close(RW.fd);
	RW.fd = -1;
	ralog("wav closed: %lld frames (%.2f s)", RW.frames, (double)RW.frames / RA_RATE);
	ra_release();
	return bytes + sizeof(h);
}

/* ── attach / detach (recorder_open / recorder_close) ───────────── */

/* RA.lock held, capture not running: bring it up for session dir `dir` */
static int ra_start_locked(const char *dir)
{
	char path[192];

	RA.ring = malloc(RA_RING_FRAMES * RA_FRAME);
	if (!RA.ring)
		return -1;
	RA.widx = 0;
	RA.nstamp = 0;
	RA.ready = 0;
	RA.rot = 0;
	RA.silent = -1;
	RA.timing_next = 0;
	RA.stop = 0;
	RA.error[0] = 0;
	RA.failed = 0;
	recorder_mkdirs(dir);          /* pre-arm runs before any recorder */
	snprintf(RA.dir, sizeof(RA.dir), "%s", dir);
	snprintf(path, sizeof(path), "%s/audio.timing", dir);
	RA.timing_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
	if (RA.timing_fd < 0)
		ralog("cannot write %s: %s", path, strerror(errno));
	RA.running = 1;
	if (pthread_create(&RA.th, NULL, ra_capture, NULL)) {
		RA.running = 0;
		free(RA.ring);
		RA.ring = NULL;
		return -1;
	}
	return 0;
}

/* A separate-mode (WAV) session is open: video waits for the capture too. */
int rec_audio_wav_active(void)
{
	return RW.run;
}

int rec_audio_ready(void)
{
	int ready;

	pthread_mutex_lock(&RA.lock);
	ready = RA.ready || RA.dead;
	pthread_mutex_unlock(&RA.lock);
	return ready;
}

int rec_audio_prearm(const char *dir)
{
	int rc = 0;

	pthread_once(&RA_once, RA_init);
	pthread_mutex_lock(&RA.lock);
	if (!RA.running && !RA.dead)
		rc = ra_start_locked(dir);
	pthread_mutex_unlock(&RA.lock);
	return rc;
}

int rec_audio_attach(struct recorder *r)
{
	int rc = 0;

	pthread_once(&RA_once, RA_init);
	mono_cond_init(&r->audio_cond);
	pthread_mutex_lock(&RA.lock);
	if (RA.dead) {
		ralog("cam%d: capture unavailable (%s)", r->cam, RA.error);
		pthread_mutex_unlock(&RA.lock);
		return -1;
	}
	RA.nusers++;
	if (!RA.running)
		rc = ra_start_locked(r->dir);
	if (rc) {
		RA.nusers--;
		pthread_mutex_unlock(&RA.lock);
		return -1;
	}
	pthread_mutex_unlock(&RA.lock);

	r->audio_run = 1;
	if (pthread_create(&r->audio_th, NULL, ra_feed, r) != 0) {
		r->audio_run = 0;
		rec_audio_detach(r);
		return -1;
	}
	ralog("cam%d: audio track on (dir %s)", r->cam, r->dir);
	return 0;
}

void rec_audio_detach(struct recorder *r)
{
	pthread_mutex_lock(&r->lock);
	r->audio_run = 0;
	pthread_cond_broadcast(&r->audio_cond);
	pthread_mutex_unlock(&r->lock);
	if (r->audio_th) {
		pthread_join(r->audio_th, NULL);
		r->audio_th = 0;
	}

	ra_release();
	pthread_cond_destroy(&r->audio_cond);
}

void rec_audio_anchor(struct recorder *r, long long boottime_ns)
{
	if (!r->audio_on)
		return;
	r->audio_anchor_ns = boottime_ns;
	r->audio_has_anchor = 1;
	r->audio_epoch++;
	pthread_cond_broadcast(&r->audio_cond);
}
