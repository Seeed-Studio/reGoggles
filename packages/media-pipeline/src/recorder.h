#ifndef RG_RECORDER_H
#define RG_RECORDER_H
#ifdef __cplusplus
extern "C" {
#endif

/* MP4 record sink: one mux channel per camera, segment rotation by
 * duration, crash-safe (repair info + .part→rename on seal). */

struct recorder;

/* Open a recorder for camera `cam` writing into `dir`.
 * w/h/fps describe the VENC stream; ve_chn is the encoder channel;
 * seg_s = segment duration (0 = single file); audio_on adds an AAC track
 * fed from the process-wide 4-slot capture (rec_audio.c). Also writes
 * <dir>/cam<N>-<epoch>.timing, one line per sealed segment.
 * Returns NULL on error. */
struct recorder *recorder_open(int cam, const char *dir,
                               int w, int h, int fps, int ve_chn,
                               int seg_s, int audio_on);

/* Must be called once the encoder has produced its SPS/PPS (VencHeaderData). */
int recorder_set_headers(struct recorder *r, const void *sps_pps /*VencHeaderData*/);

/* Feed one encoded stream (call BEFORE AW_MPI_VENC_ReleaseStream). The
 * muxer copies what it needs. Returns 0 on success. */
int recorder_feed(struct recorder *r, const void *venc_stream /*VENC_STREAM_S*/,
                  int is_iframe);

/* Seal the current segment and stop. Returns total bytes written. */
long long recorder_close(struct recorder *r);

/* Start the shared audio capture before any recorder exists (the ALSA
 * open takes ~300 ms on this board; a recorder opened later joins it). */
int rec_audio_ready(void);
int rec_audio_wav_active(void);
int rec_audio_prearm(const char *dir);

/* The codec selection of the next capture: mics = "Mic Mask" (a bit per
 * mic, 0 = leave), gain = "Record Gain" in dB (INT_MIN = leave). A running
 * capture that no recorder uses takes a different selection by stopping;
 * the next open starts it again. 0 = in place, -1 = the codec refused. */
int rec_audio_configure(int mics, int gain);
void rec_audio_capture_stop(void);

/* n AAC encoders, created and warmed up before any pipeline exists:
 * creating one stalls the board for ~0.5 s. They are kept for the
 * process lifetime and used by the recorders' audio tracks. */
int rec_audio_encoders(int n);

/* The session's separate audio mode: every captured 4-slot frame into
 * <dir>/audio.wav (S16_LE 16 kHz 4 ch). Close seals the header and
 * returns the file size in bytes. */
int rec_audio_wav_open(const char *dir);
long long rec_audio_wav_close(void);

/* Status for the ctrl socket / log line. */
struct recorder_status {
    int active;
    int segments;
    long long bytes;
    long long frames;
    char current_file[160];
};
void recorder_status_get(struct recorder *r, struct recorder_status *out);

/* Introspection for the thumbnail hook in the frame loop. */
int recorder_started(struct recorder *r);       /* first frame fed */
int recorder_segments(struct recorder *r);       /* segments opened so far */
long long recorder_seg_frames(struct recorder *r); /* frames in current segment */
int recorder_seg_seconds(struct recorder *r);      /* configured segment length */
const char *recorder_dir(struct recorder *r);    /* session dir */
const char *recorder_base(struct recorder *r);   /* file base name, e.g. cam0-<epoch> */

/* Free-space guard: refuse to open when fewer than `reserve_mb` megs. */
long long recorder_free_bytes(const char *dir);

#ifdef __cplusplus
}
#endif
#endif
