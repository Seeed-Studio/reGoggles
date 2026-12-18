#ifndef RG_RECORDER_PRIV_H
#define RG_RECORDER_PRIV_H
/* recorder.c (mux + segments) and rec_audio.c (AAC track) share the
 * per-camera recorder state. Public entry points stay in recorder.h. */
#include <pthread.h>

#include <include/media/mm_comm_venc.h>
#include <include/media/mm_comm_aenc.h>

#include "recorder.h"

struct recorder {
    int cam;
    char dir[128];
    int seg_s;
    int ve_chn;
    int mux_chn;
    int active;
    int headers_set;
    int segments;
    long long bytes;
    long long frames;
    int wait_idr;
    char base[64];          /* cam<N>-<startepoch> */
    char current_part[160];
    char current_final[160];
    /* AAC audio track (optional): one encoder + feed thread per recorder,
     * frame 0 aligned to the first video frame of the current segment */
    int audio_on;
    pthread_cond_t audio_cond;
    pthread_t audio_th;
    int audio_run;
    int audio_has_anchor;
    int audio_enc_ok;              /* AAC encoder: 0 being created, 1 ready, -1 none */
    int audio_flush;         /* rotation: push the held frames into the old mux */
    int audio_gone;          /* feed thread left with an error */
    int audio_epoch;        /* bumped by every anchor (segment rotation) */
    long long audio_anchor_ns;
    pthread_mutex_t lock;
    /* sync fit: (mPTS, boottime_ns) pairs over the first frames */
    long long pts0, bt0;
    int fit_n;
    double pts_per_ns;      /* slope; should be ~1 if mPTS is µs */
    /* recorder-driven segmentation */
    long long seg_start_pts;    /* µs */
    /* <base>.timing: the frames of the segment being written */
    int timing_fd;
    long long seg_first_pts, seg_last_pts;   /* µs */
    long long seg_frames;
    VencHeaderData hdr;
    int w, h, fps;
    /* writer thread: every muxer call runs here, so slow storage never
     * stalls the capture thread (the frames only get copied into the queue) */
    struct rpkt *qhead, *qtail;
    int qcount;
    long long qbytes;
    pthread_mutex_t qlock;
    pthread_cond_t qcond;
    pthread_t wth;
    int wrun;
    struct rslot *slots;    /* packet buffers, allocated at open */
    int nslots;
    int free_head;
    long long unpooled;     /* packets larger than the pool's classes */
    int mux_epoch;         /* the audio anchor the open mux belongs to */
    int drop_until_idr;    /* the queue overflowed: skip to the next IDR */
    long long dropped;
};

struct rpkt {
    struct rpkt *next;
    int audio;
    int epoch;             /* audio: the anchor it was encoded for */
    int iframe;
    unsigned char *data;   /* video: the stream's segments back to back */
    int slot;              /* pool index, -1 = malloc'd */
    VENC_PACK_S pack;      /* video: the encoder's pack, pointers into data */
    AUDIO_STREAM_S ast;    /* audio: pStream/pStreamExtra into data */
};

/* a fixed buffer of the recorder's packet pool */
struct rslot {
    struct rpkt pkt;       /* valid while the slot is in use */
    unsigned char *buf;
    size_t cap;
    int next;              /* free list, -1 = end */
};

/* rec_audio.c → the writer queue (never blocks, drops when the queue is full) */
int recorder_queue_audio(struct recorder *r, const AUDIO_STREAM_S *st, int epoch);

long long recorder_now_ns(void);
int recorder_mkdirs(const char *path);

/* rec_audio.c */
int rec_audio_attach(struct recorder *r);
void rec_audio_detach(struct recorder *r);
int rec_audio_ready(void);        /* first period captured, or capture dead */
/* The video frame at boottime_ns opens a segment: the AAC frame 0 of
 * that segment starts there. Called with r->lock held. */
void rec_audio_anchor(struct recorder *r, long long boottime_ns);

#endif
