/* MP4 record sink — one MUX channel per camera.
 *
 * Feed path: camera_stream_one() hands the VENC_STREAM_S here BEFORE it
 * releases the stream; the frame is copied into a queue and a writer
 * thread feeds the muxer, so the muxer's file writes never hold up the
 * capture (see writer_thread).
 * Segment rotation: the recorder cuts on the first IDR at/after seg_s
 * (mux_cb's NEED_NEXT_FD path is unused: the muxer's own duration check
 * fired on the very first frame with small values, bench 2026-11-23).
 *
 * Crash safety: mAddRepairInfo=1 + 1 s frame tags → a power loss loses
 * ≤1 s; each segment is written as <name>.part and renamed to .mp4 on
 * seal so the Files UI never shows a half-written file as complete.
 *
 * <base>.timing maps every sealed segment onto CLOCK_BOOTTIME: one line
 * per segment, "<seg> <first_frame_ns> <last_frame_ns> <frames>" — a
 * segment's MP4 timestamps restart at 0, this is what places it on the
 * session clock next to the IMU and audio tracks. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <pthread.h>
#include <sys/prctl.h>

#include <include/media/mm_comm_venc.h>
#include <include/media/mm_comm_aenc.h>
#include <include/media/mm_comm_aio.h>
#include <include/media/mpi_mux.h>
#include <include/media/mm_common.h>

#include "recorder_priv.h"

#define MUX_MAX_CHN_NUM 16
#define RESERVE_MB_DEFAULT 64
#define FALLOCATE_LEN 0
#define AAC_CHANS 2       /* the vendor encoder is stereo-only */
#define AAC_SPF   1024
#define AAC_RATE  16000
/* packet pool of the writer queue: sizes from the recorded streams */
#define SLOT_SMALL (16 << 10)     /* P-frames: 4 kB typical, 40 kB seen */
#define SLOT_LARGE (256 << 10)    /* I-frames: 90-206 kB seen */
#define SLOT_FIRST (512 << 10)    /* the first IDR of a file: 495 kB seen */
#define N_SLOT_SMALL 12
#define N_SLOT_LARGE 3
#define N_SLOT_FIRST 1

#define alogd(fmt, ...) fprintf(stderr, "rec: " fmt "\n", ##__VA_ARGS__)
#define alogw(fmt, ...) fprintf(stderr, "rec WARN: " fmt "\n", ##__VA_ARGS__)
#define aloge(fmt, ...) fprintf(stderr, "rec ERR: " fmt "\n", ##__VA_ARGS__)

long long recorder_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

long long recorder_free_bytes(const char *dir)
{
	struct statvfs st;
	if (statvfs(dir, &st) != 0)
		return -1;
	return (long long)st.f_bavail * st.f_frsize;
}

int recorder_mkdirs(const char *path)
{
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	return mkdir(tmp, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static void seg_names(struct recorder *r, char *part, size_t plen,
                      char *final, size_t flen)
{
	snprintf(part, plen, "%s/%s-%03d.mp4.part", r->dir, r->base, r->segments);
	snprintf(final, flen, "%s/%s-%03d.mp4", r->dir, r->base, r->segments);
}

static int seal_current(struct recorder *r)
{
	if (!r->current_part[0])
		return 0;
	/* the muxer has flushed (StopChn / SwitchFd already wrote the moov);
	 * fsync the data then atomically publish the file */
	int fd = open(r->current_part, O_RDONLY);
	if (fd >= 0) {
		fsync(fd);
		/* a sealed segment is not read again here: drop its page cache,
		 * two cameras fill ~30 MB of cache per minute and push the
		 * libraries out of a 70 MB kernel */
		posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
		close(fd);
	}
	if (rename(r->current_part, r->current_final) != 0) {
		aloge("recorder cam%d: rename %s → %s failed: %s",
		      r->cam, r->current_part, r->current_final, strerror(errno));
		return -1;
	}
	struct stat st;
	long long sz = stat(r->current_final, &st) == 0 ? (long long)st.st_size : 0;
	if (sz == 0) {
		/* a segment that never got a frame (stop arrived before the
		 * camera finished building) must not surface as an empty file */
		unlink(r->current_final);
		alogd("recorder cam%d: segment %d was empty, removed", r->cam, r->segments - 1);
		r->current_final[0] = 0;
		r->current_part[0] = 0;
		return 0;
	}
	if (r->timing_fd >= 0)
		dprintf(r->timing_fd, "%d %lld %lld %lld\n", r->segments - 1,
			r->seg_first_pts * 1000, r->seg_last_pts * 1000, r->seg_frames);
	r->seg_first_pts = 0;
	r->seg_last_pts = 0;
	r->seg_frames = 0;
	r->bytes += sz;
	alogd("recorder cam%d: sealed %s (%lld B)", r->cam, r->current_final, sz);
	r->current_part[0] = 0;
	return 0;
}

/* Open the next segment file and remember its names. Called with lock held. */
static int open_next_segment(struct recorder *r, int *out_fd)
{
	char part[160], final[160];
	seg_names(r, part, sizeof(part), final, sizeof(final));
	int fd = open(part, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		aloge("recorder cam%d: open %s failed: %s", r->cam, part, strerror(errno));
		return -1;
	}
	snprintf(r->current_part, sizeof(r->current_part), "%s", part);
	snprintf(r->current_final, sizeof(r->current_final), "%s", final);
	r->segments++;
	*out_fd = fd;
	return 0;
}

/* Muxer callback: runs on the muxer's thread. NEED_NEXT_FD = the current
 * file reached mMaxFileDuration; we must hand it the next fd. */
static ERRORTYPE mux_cb(void *cookie, MPP_CHN_S *chn, MPP_EVENT_TYPE ev,
                        void *edata)
{
	struct recorder *r = cookie;
	(void)chn;
	switch (ev) {
	case MPP_EVENT_NEED_NEXT_FD: {
		int fd = -1;
		pthread_mutex_lock(&r->lock);
		/* the muxer finished the current file: publish it */
		if (seal_current(r) != 0) { pthread_mutex_unlock(&r->lock); return -1; }
		if (open_next_segment(r, &fd) != 0) { pthread_mutex_unlock(&r->lock); return -1; }
		AW_MPI_MUX_SwitchFd(r->mux_chn, fd, FALLOCATE_LEN);
		close(fd);
		pthread_mutex_unlock(&r->lock);
		return SUCCESS;
	}
	case MPP_EVENT_RECORD_DONE:
		alogd("recorder cam%d: record done (muxChn %d)", r->cam, *(int *)edata);
		break;
	default:
		break;
	}
	return SUCCESS;
}

static void fill_attr(struct recorder *r, MUX_CHN_ATTR_S *attr)
{
	memset(attr, 0, sizeof(*attr));
	attr->mVideoAttrValidNum = 1;
	attr->mVideoAttr[0].mWidth = r->w;
	attr->mVideoAttr[0].mHeight = r->h;
	attr->mVideoAttr[0].mVideoFrmRate = r->fps * 1000;
	attr->mVideoAttr[0].mVideoEncodeType = PT_H264;
	attr->mVideoAttr[0].mVeChn = r->ve_chn;
	attr->mVideoAttr[0].mRotateDegree = 0;
	attr->mAudioEncodeType = PT_MAX;
	if (r->audio_on) {
		attr->mChannels = AAC_CHANS;
		attr->mBitsPerSample = 16;
		attr->mSampleRate = AAC_RATE;
		attr->mSamplesPerFrame = AAC_SPF;
		attr->mAudioEncodeType = PT_AAC;
	}
	attr->mTextEncodeType = PT_MAX;
	attr->mMediaFileFormat = MEDIA_FILE_FORMAT_MP4;
	attr->mMaxFileDuration = 0;   /* segmentation is done by the recorder:
	                               * the muxer's own duration check fired on
	                               * the very first frame with small values
	                               * (bench 2026-11-23: 5s → instant switch,
	                               * 600s fine) — not trusted */
	attr->mCallbackOutFlag = FALSE;
	attr->mFsWriteMode = FSWRITEMODE_SIMPLECACHE;
	attr->mSimpleCacheSize = 64 * 1024;
	attr->mAddRepairInfo = 1;
	attr->mMaxFrmsTagInterval = 1000000;
}

static void *writer_thread(void *arg);
static void slots_free(struct recorder *r);

/* Create + register + bind a mux channel on r->current_part. */
static int mux_create(struct recorder *r)
{
	int fd = open(r->current_part, O_RDWR, 0644);
	if (fd < 0) {
		aloge("recorder cam%d: reopen %s failed: %s", r->cam, r->current_part, strerror(errno));
		return -1;
	}
	MUX_CHN_ATTR_S attr;
	fill_attr(r, &attr);
	int got = -1;
	for (int ch = 0; ch < MUX_MAX_CHN_NUM; ch++) {
		ERRORTYPE ret = AW_MPI_MUX_CreateChn(ch, &attr, fd, FALLOCATE_LEN);
		if (ret == SUCCESS) { got = ch; break; }
		if (ret != ERR_MUX_EXIST)
			alogw("recorder cam%d: CreateChn(%d) ret=0x%x, trying next", r->cam, ch, ret);
	}
	close(fd);
	if (got < 0)
		return -1;
	MPPCallbackInfo cb;
	memset(&cb, 0, sizeof(cb));
	cb.cookie = r;
	cb.callback = mux_cb;
	AW_MPI_MUX_RegisterCallback(got, &cb);
	AW_MPI_MUX_SetVeChnBindStreamId(got, r->ve_chn, 0);
	if (r->hdr.nLength > 0)
		AW_MPI_MUX_SetH264SpsPpsInfo(got, r->ve_chn, &r->hdr);
	return got;
}

struct recorder *recorder_open(int cam, const char *dir,
                               int w, int h, int fps, int ve_chn, int seg_s,
                               int audio_on)
{
	char path[192];

	if (recorder_mkdirs(dir) != 0) {
		aloge("recorder cam%d: mkdir %s failed: %s", cam, dir, strerror(errno));
		return NULL;
	}
	long long freeb = recorder_free_bytes(dir);
	alogd("recorder cam%d: dir=%s free=%lld KB", cam, dir, freeb >> 10);
	if (freeb >= 0 && freeb < (long long)RESERVE_MB_DEFAULT << 20) {
		aloge("recorder cam%d: only %lld KB free under %s, refusing",
		      cam, freeb >> 10, dir);
		return NULL;
	}
	struct recorder *r = calloc(1, sizeof(*r));
	if (!r)
		return NULL;
	r->cam = cam;
	r->seg_s = seg_s > 0 ? seg_s : 0;
	r->ve_chn = ve_chn;
	r->audio_on = audio_on;
	r->timing_fd = -1;
	r->w = w; r->h = h; r->fps = fps;
	r->active = 1;
	pthread_mutex_init(&r->lock, NULL);
	snprintf(r->dir, sizeof(r->dir), "%s", dir);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	snprintf(r->base, sizeof(r->base), "cam%d-%lld", cam, (long long)ts.tv_sec);
	snprintf(path, sizeof(path), "%s/%s.timing", dir, r->base);
	r->timing_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
	if (r->timing_fd < 0)
		alogw("recorder cam%d: cannot write %s: %s", cam, path, strerror(errno));

	int fd;
	if (open_next_segment(r, &fd) != 0) {
		if (r->timing_fd >= 0)
			close(r->timing_fd);
		free(r);
		return NULL;
	}
	close(fd);
	/* the capture starts before the mux so the first video frame has
	 * audio behind it; without a capture the track is simply absent */
	if (r->audio_on && rec_audio_attach(r) != 0)
		r->audio_on = 0;
	r->mux_chn = mux_create(r);
	if (r->mux_chn < 0)
		aloge("recorder cam%d: no free MUX channel", cam);
	pthread_mutex_init(&r->qlock, NULL);
	pthread_cond_init(&r->qcond, NULL);
	r->nslots = N_SLOT_SMALL + N_SLOT_LARGE + N_SLOT_FIRST;
	r->slots = calloc(r->nslots, sizeof(*r->slots));
	r->free_head = -1;
	if (r->slots) {
		for (r->nslots = 0; r->nslots < N_SLOT_SMALL + N_SLOT_LARGE + N_SLOT_FIRST; r->nslots++) {
			struct rslot *sl = &r->slots[r->nslots];
			sl->cap = r->nslots < N_SLOT_SMALL ? SLOT_SMALL :
				  r->nslots < N_SLOT_SMALL + N_SLOT_LARGE ? SLOT_LARGE : SLOT_FIRST;
			sl->buf = malloc(sl->cap);
			if (!sl->buf)
				break;
			memset(sl->buf, 0, sl->cap);      /* resident from here on */
			sl->next = r->free_head;
			r->free_head = r->nslots;
		}
	}
	r->wrun = 1;
	if (r->mux_chn >= 0 && pthread_create(&r->wth, NULL, writer_thread, r) == 0) {
		alogd("recorder cam%d: open muxChn=%d dir=%s seg=%ds %dx%d@%d audio=%d",
		      cam, r->mux_chn, dir, r->seg_s, w, h, fps, r->audio_on);
		return r;
	}
	if (r->mux_chn >= 0) {
		aloge("recorder cam%d: cannot start the writer thread", cam);
		AW_MPI_MUX_DestroyChn(r->mux_chn);
	}
	rec_audio_detach(r);
	unlink(r->current_part);
	if (r->timing_fd >= 0)
		close(r->timing_fd);
	slots_free(r);
	pthread_mutex_destroy(&r->qlock);
	pthread_cond_destroy(&r->qcond);
	pthread_mutex_destroy(&r->lock);
	free(r);
	return NULL;
}

int recorder_set_headers(struct recorder *r, const void *sps_pps)
{
	if (!r)
		return -1;
	pthread_mutex_lock(&r->lock);
	memcpy(&r->hdr, sps_pps, sizeof(r->hdr));
	pthread_mutex_unlock(&r->lock);
	ERRORTYPE ret = AW_MPI_MUX_SetH264SpsPpsInfo(r->mux_chn, r->ve_chn, &r->hdr);
	if (ret != SUCCESS) {
		aloge("recorder cam%d: SetH264SpsPpsInfo ret=0x%x", r->cam, ret);
		return -1;
	}
	ERRORTYPE ret2 = AW_MPI_MUX_StartChn(r->mux_chn);
	if (ret2 != SUCCESS) {
		aloge("recorder cam%d: StartChn ret=0x%x", r->cam, ret2);
		return -1;
	}
	pthread_mutex_lock(&r->lock);
	r->headers_set = 1;         /* the writer sends from here on */
	pthread_mutex_unlock(&r->lock);
	alogd("recorder cam%d: mux started", r->cam);
	return 0;
}

/* ── writer queue ────────────────────────────────────────────────
 * The muxer's file writes block for tens of ms whenever the kernel
 * throttles the dirty page cache; on the capture thread that cost
 * frames every few seconds. The capture and audio threads only copy
 * into this queue, the writer thread makes every muxer call.
 * The packets come from a small pool of fixed buffers allocated and
 * touched when the recorder opens: a malloc on the capture thread
 * faults in fresh pages, and under dirty-page pressure a fault can wait
 * for reclaim for a second or more. A pool that is used up means the
 * storage fell seconds behind: the frames are then dropped and the
 * file continues at the next IDR, never buffered at the cost of the
 * capture. */
#define Q_MAX_PKTS 64
#define Q_MAX_BYTES (3 << 20)

static long long pkt_bytes(const struct rpkt *p)
{
	return p->audio ? (long long)p->ast.mLen + p->ast.mExtraLen
			: (long long)p->pack.mLen0 + p->pack.mLen1 + p->pack.mLen2;
}

static void slots_free(struct recorder *r)
{
	for (int i = 0; i < r->nslots; i++)
		free(r->slots[i].buf);
	free(r->slots);
	r->slots = NULL;
	r->nslots = 0;
}

/* what no slot class holds (a frame larger than the first IDR); it may
 * fault */
static struct rpkt *pkt_alloc_malloc(size_t need)
{
	struct rpkt *p = calloc(1, sizeof(*p));
	if (p)
		p->data = malloc(need);
	if (!p || !p->data) {
		free(p ? p->data : NULL);
		free(p);
		return NULL;
	}
	p->slot = -1;
	return p;
}

/* a pooled packet for `need` bytes; NULL when no slot is free (the
 * caller drops the frame). The smallest free class that fits: a P-frame
 * must not take the slot an I-frame needs. */
static struct rpkt *pkt_alloc(struct recorder *r, size_t need)
{
	static const size_t caps[] = { SLOT_SMALL, SLOT_LARGE, SLOT_FIRST };
	struct rpkt *p;
	int prev = -1, i;

	if (need > SLOT_FIRST) {
		r->unpooled++;
		return pkt_alloc_malloc(need);
	}
	pthread_mutex_lock(&r->qlock);
	i = -1;
	for (int c = 0; i < 0 && c < 3; c++) {
		if (need > caps[c])
			continue;
		for (prev = -1, i = r->free_head; i >= 0; prev = i, i = r->slots[i].next)
			if (r->slots[i].cap == caps[c])
				break;
	}
	if (i >= 0) {
		if (prev < 0)
			r->free_head = r->slots[i].next;
		else
			r->slots[prev].next = r->slots[i].next;
		pthread_mutex_unlock(&r->qlock);
		p = &r->slots[i].pkt;
		memset(p, 0, sizeof(*p));
		p->slot = i;
		p->data = r->slots[i].buf;
		return p;
	}
	pthread_mutex_unlock(&r->qlock);
	return NULL;
}

static void pkt_free(struct recorder *r, struct rpkt *p)
{
	if (p->slot >= 0) {
		pthread_mutex_lock(&r->qlock);
		r->slots[p->slot].next = r->free_head;
		r->free_head = p->slot;
		pthread_mutex_unlock(&r->qlock);
		return;
	}
	free(p->data);
	free(p);
}

static void pkts_free(struct recorder *r, struct rpkt *list)
{
	while (list) {
		struct rpkt *next = list->next;
		pkt_free(r, list);
		list = next;
	}
}

/* 0 queued, -1 dropped (freed): the queue is full or the recorder closes */
static int queue_put(struct recorder *r, struct rpkt *p)
{
	int queued = 0, lost = 0;
	pthread_mutex_lock(&r->qlock);
	if (!r->wrun) {
		/* closing: what the encoder still delivers is not wanted */
	} else if (r->qcount >= Q_MAX_PKTS ||
		   r->qbytes + pkt_bytes(p) > Q_MAX_BYTES) {
		lost = 1;
	} else {
		p->next = NULL;
		if (r->qtail)
			r->qtail->next = p;
		else
			r->qhead = p;
		r->qtail = p;
		r->qcount++;
		r->qbytes += pkt_bytes(p);
		pthread_cond_signal(&r->qcond);
		queued = 1;
	}
	pthread_mutex_unlock(&r->qlock);
	if (!queued) {
		r->dropped += lost;
		pkt_free(r, p);
	}
	return queued ? 0 : -1;
}

/* the queued packets, oldest first (the queue is left empty) */
static struct rpkt *queue_take_all(struct recorder *r)
{
	struct rpkt *list;
	pthread_mutex_lock(&r->qlock);
	list = r->qhead;
	r->qhead = r->qtail = NULL;
	r->qcount = 0;
	r->qbytes = 0;
	pthread_mutex_unlock(&r->qlock);
	return list;
}

/* a taken list goes back in front of what was queued since */
static void queue_push_front(struct recorder *r, struct rpkt *list)
{
	struct rpkt *tail = list;
	if (!list)
		return;
	while (tail->next)
		tail = tail->next;
	pthread_mutex_lock(&r->qlock);
	tail->next = r->qhead;
	r->qhead = list;
	if (!r->qtail)
		r->qtail = tail;
	for (struct rpkt *p = list; p; p = p->next) {
		r->qcount++;
		r->qbytes += pkt_bytes(p);
	}
	pthread_cond_signal(&r->qcond);
	pthread_mutex_unlock(&r->qlock);
}

int recorder_queue_audio(struct recorder *r, const AUDIO_STREAM_S *st, int epoch)
{
	struct rpkt *p;
	unsigned char *data;
	unsigned int n = st->mLen, x = st->mExtraLen;

	if (!r || !r->wrun)
		return -1;
	p = pkt_alloc(r, (size_t)n + x);
	if (!p) {
		r->dropped++;
		return -1;
	}
	data = p->data;
	if (n)
		memcpy(data, st->pStream, n);
	if (x)
		memcpy(data + n, st->pStreamExtra, x);
	p->audio = 1;
	p->epoch = epoch;
	p->data = data;
	p->ast = *st;
	p->ast.pStream = n ? data : NULL;
	p->ast.pStreamExtra = x ? data + n : NULL;
	return queue_put(r, p);
}

/* Seal the current segment and start the next one; the IDR at `pts`
 * (µs) opens it. Runs on the writer thread: the audio queued up to here
 * goes into the file being sealed, the video queued meanwhile belongs to
 * the next segment and comes back as `deferred` (oldest first). */
static int rotate_segment(struct recorder *r, long long pts, struct rpkt **deferred)
{
	struct rpkt *list, *p, *dtail = NULL;
	long long t0 = recorder_now_ns();
	int fd, rc;

	*deferred = NULL;
	/* the audio of the old segment goes first: the encoder still holds a
	 * few frames and they belong to the file being sealed. Polled, not
	 * waited on audio_cond: that one is destroyed while a recorder
	 * closes. */
	pthread_mutex_lock(&r->lock);
	if (r->audio_on && r->audio_run && !r->audio_gone) {
		long long t0 = recorder_now_ns();
		r->audio_flush = 1;
		pthread_cond_broadcast(&r->audio_cond);
		while (r->audio_flush && recorder_now_ns() - t0 < 400000000LL) {
			pthread_mutex_unlock(&r->lock);
			usleep(5000);
			pthread_mutex_lock(&r->lock);
		}
		if (r->audio_flush)
			alogw("recorder cam%d: audio flush timed out", r->cam);
	}
	pthread_mutex_unlock(&r->lock);

	list = queue_take_all(r);
	while (list) {
		p = list;
		list = p->next;
		p->next = NULL;
		if (p->audio && p->epoch == r->mux_epoch) {
			if (AW_MPI_MUX_SendAudioStreamSync(r->mux_chn, &p->ast, 1) != SUCCESS)
				alogw("recorder cam%d: SendAudioStreamSync failed", r->cam);
			pkt_free(r, p);
		} else {
			if (dtail)
				dtail->next = p;
			else
				*deferred = p;
			dtail = p;
		}
	}

	AW_MPI_MUX_StopChn(r->mux_chn, FALSE);
	AW_MPI_MUX_DestroyChn(r->mux_chn);
	pthread_mutex_lock(&r->lock);
	seal_current(r);
	rc = open_next_segment(r, &fd);
	if (rc == 0) {
		close(fd);
		r->mux_chn = mux_create(r);
		if (r->mux_chn >= 0)
			AW_MPI_MUX_StartChn(r->mux_chn);
		else
			rc = -1;
	}
	if (rc == 0) {
		rec_audio_anchor(r, pts * 1000);   /* the new segment's audio frame 0 */
		r->mux_epoch = r->audio_epoch;
	}
	r->seg_start_pts = 0;
	alogd("recorder cam%d: rotated to segment %d (muxChn=%d) in %lld ms",
	      r->cam, r->segments - 1, r->mux_chn, (recorder_now_ns() - t0) / 1000000);
	pthread_mutex_unlock(&r->lock);
	return rc;
}

/* One video packet into the mux, with the segmentation decision. Runs
 * on the writer thread; r->lock is held for the bookkeeping only. */
static void writer_video(struct recorder *r, struct rpkt *p)
{
	VENC_PACK_S *pk = &p->pack;
	int is_iframe = p->iframe;
	long long pts = (long long)pk->mPTS;
	struct rpkt *deferred = NULL;
	VENC_STREAM_S st;
	int cut;

	pthread_mutex_lock(&r->lock);
	if (!r->active || !r->headers_set || (r->frames == 0 && !is_iframe) ||
	    ((r->audio_on || rec_audio_wav_active()) && r->frames == 0 &&
	     (!rec_audio_ready() || (r->audio_on && r->audio_enc_ok == 0)))) {
		/* recorder stopped, StartChn not done, or the file must start on
		 * an IDR with its audio behind it: the next IDR opens the file
		 * (no silent lead-in, and the encoder's startup stall lands on
		 * no frame) */
		pthread_mutex_unlock(&r->lock);
		return;
	}
	if (r->seg_start_pts == 0)
		r->seg_start_pts = pts;          /* first frame of this segment */
	/* cut on the first IDR at/after seg_s. mPTS is µs (measured: 0.001
	 * units/ns), so compare in µs. A start-up stall can jump the PTS past
	 * seg_s with only a frame or two in the file: that segment runs to
	 * the next IDR instead of being sealed as a clip too short for its
	 * own thumbnail. */
	cut = r->seg_s > 0 && is_iframe && r->frames > 0 && r->seg_frames >= 5 &&
	      pts - r->seg_start_pts >= (long long)r->seg_s * 1000000LL;
	pthread_mutex_unlock(&r->lock);

	if (cut) {
		if (rotate_segment(r, pts, &deferred) != 0) {
			aloge("recorder cam%d: rotate failed, stopping recorder", r->cam);
			pkts_free(r, deferred);
			pthread_mutex_lock(&r->lock);
			r->active = 0;
			pthread_mutex_unlock(&r->lock);
			return;
		}
		pthread_mutex_lock(&r->lock);
		r->seg_start_pts = pts;          /* this IDR opens the new segment */
		pthread_mutex_unlock(&r->lock);
	} else if (r->frames == 0) {
		/* the file's first frame: audio frame 0 starts here */
		pthread_mutex_lock(&r->lock);
		rec_audio_anchor(r, pts * 1000);
		r->mux_epoch = r->audio_epoch;
		pthread_mutex_unlock(&r->lock);
	}

	memset(&st, 0, sizeof(st));
	st.mPackCount = 1;
	st.mpPack = pk;
	ERRORTYPE ret = AW_MPI_MUX_SendVideoStreamSync(r->mux_chn, &st, 0);
	if (ret != SUCCESS) {
		alogw("recorder cam%d: SendVideoStreamSync ret=0x%x", r->cam, ret);
	} else {
		pthread_mutex_lock(&r->lock);
		if (r->seg_frames == 0)
			r->seg_first_pts = pts;
		r->seg_last_pts = pts;
		r->seg_frames++;
		r->frames++;
		if (r->frames % 30 == 1)
			alogd("recorder cam%d: fed %lld frames, pts=%llu len=%u iframe=%d "
			      "mux=%d active=%d", r->cam, r->frames,
			      (unsigned long long)pk->mPTS,
			      pk->mLen0 + pk->mLen1 + pk->mLen2,
			      is_iframe, r->mux_chn, r->active);
		pthread_mutex_unlock(&r->lock);
	}
	/* the video queued during the rotation follows the IDR into the new
	 * segment */
	queue_push_front(r, deferred);
}

static void *writer_thread(void *arg)
{
	struct recorder *r = arg;
	struct rpkt *p;

	prctl(PR_SET_NAME, (unsigned long)"rec-writer", 0, 0, 0);
	for (;;) {
		pthread_mutex_lock(&r->qlock);
		while (!r->qhead && r->wrun)
			pthread_cond_wait(&r->qcond, &r->qlock);
		p = r->qhead;
		if (p) {
			r->qhead = p->next;
			if (!r->qhead)
				r->qtail = NULL;
			r->qcount--;
			r->qbytes -= pkt_bytes(p);
		}
		pthread_mutex_unlock(&r->qlock);
		if (!p)
			break;                      /* closing and drained */
		if (p->audio) {
			/* audio encoded for an earlier segment has no file */
			if (p->epoch == r->mux_epoch &&
			    AW_MPI_MUX_SendAudioStreamSync(r->mux_chn, &p->ast, 1) != SUCCESS)
				alogw("recorder cam%d: SendAudioStreamSync failed", r->cam);
			pkt_free(r, p);
		} else {
			writer_video(r, p);
			pkt_free(r, p);
		}
	}
	return NULL;
}

int recorder_feed(struct recorder *r, const void *vs, int is_iframe)
{
	VENC_STREAM_S *s = (VENC_STREAM_S *)vs;
	struct rpkt *p;
	unsigned char *data;
	unsigned int n0, n1, n2;

	if (!r || !r->active)
		return 0;
	if (r->drop_until_idr && !is_iframe) {
		r->dropped++;
		return 0;
	}
	n0 = s->mpPack->mLen0;
	n1 = s->mpPack->mLen1;
	n2 = s->mpPack->mLen2;
	p = pkt_alloc(r, (size_t)n0 + n1 + n2);
	if (!p) {
		r->drop_until_idr = 1;
		r->dropped++;
		return 0;
	}
	data = p->data;
	/* sync fit over the first 60 frames: mPTS unit/domain vs boottime */
	if (r->fit_n < 60) {
		long long bt = recorder_now_ns();
		long long pts = (long long)s->mpPack->mPTS;
		if (r->fit_n == 0) {
			r->pts0 = pts; r->bt0 = bt;
		} else if (r->fit_n == 59) {
			r->pts_per_ns = (double)(pts - r->pts0) / (double)(bt - r->bt0);
			alogd("recorder cam%d: mPTS advances %.4f units per ns "
			      "(1.0 = ns, 0.001 = µs), offset pts-boottime=%lld us",
			      r->cam, r->pts_per_ns, r->pts0 - r->bt0 / 1000);
		}
		r->fit_n++;
	}
	if (n0)
		memcpy(data, s->mpPack->mpAddr0, n0);
	if (n1)
		memcpy(data + n0, s->mpPack->mpAddr1, n1);
	if (n2)
		memcpy(data + n0 + n1, s->mpPack->mpAddr2, n2);
	p->iframe = is_iframe;
	p->data = data;
	p->pack = *s->mpPack;
	p->pack.mpAddr0 = n0 ? data : NULL;
	p->pack.mpAddr1 = n1 ? data + n0 : NULL;
	p->pack.mpAddr2 = n2 ? data + n0 + n1 : NULL;
	if (queue_put(r, p) != 0)
		r->drop_until_idr = 1;      /* a gap: the file continues at the next IDR */
	else if (is_iframe)
		r->drop_until_idr = 0;
	return 0;
}

long long recorder_close(struct recorder *r)
{
	if (!r)
		return 0;
	rec_audio_detach(r);
	/* the writer drains what is queued, then leaves */
	pthread_mutex_lock(&r->qlock);
	r->wrun = 0;
	pthread_cond_broadcast(&r->qcond);
	pthread_mutex_unlock(&r->qlock);
	pthread_join(r->wth, NULL);
	pthread_mutex_lock(&r->lock);
	if (r->active) {
		AW_MPI_MUX_StopChn(r->mux_chn, FALSE);   /* flush + write moov */
		r->active = 0;
	}
	AW_MPI_MUX_DestroyChn(r->mux_chn);
	seal_current(r);
	if (r->timing_fd >= 0) {
		fsync(r->timing_fd);
		close(r->timing_fd);
	}
	/* fsync the directory so the rename survives a crash */
	int dfd = open(r->dir, O_RDONLY);
	if (dfd >= 0) { fsync(dfd); close(dfd); }
	if (r->dropped)
		alogw("recorder cam%d: %lld frames dropped at the writer queue",
		      r->cam, r->dropped);
	if (r->unpooled)
		alogd("recorder cam%d: %lld packets larger than the pool", r->cam, r->unpooled);
	alogd("recorder cam%d: closed, %d segments, %lld frames, %lld B",
	      r->cam, r->segments, r->frames, r->bytes);
	pthread_mutex_unlock(&r->lock);
	long long total = r->bytes;
	pthread_mutex_destroy(&r->lock);
	pthread_mutex_destroy(&r->qlock);
	pthread_cond_destroy(&r->qcond);
	slots_free(r);
	free(r);
	return total;
}

int recorder_started(struct recorder *r) { return r && r->frames > 0; }
int recorder_segments(struct recorder *r) { return r ? r->segments : 0; }
long long recorder_seg_frames(struct recorder *r) { return r ? r->seg_frames : 0; }
int recorder_seg_seconds(struct recorder *r) { return r ? r->seg_s : 0; }
const char *recorder_dir(struct recorder *r) { return r ? r->dir : ""; }
const char *recorder_base(struct recorder *r) { return r ? r->base : ""; }

void recorder_status_get(struct recorder *r, struct recorder_status *out)
{
	memset(out, 0, sizeof(*out));
	if (!r)
		return;
	pthread_mutex_lock(&r->lock);
	out->active = r->active;
	out->segments = r->segments;
	out->bytes = r->bytes;
	out->frames = r->frames;
	snprintf(out->current_file, sizeof(out->current_file), "%s", r->current_final);
	pthread_mutex_unlock(&r->lock);
}
