/*
 * Dual-camera RTSP H264 streamer for reGlasses (V861)
 *
 * Uses Allwinner MPP framework (AW_MPI_VI + AW_MPI_VENC) for dual
 * VIN→ISP→VENC H264 pipelines, and TinyServer for RTSP serving.
 * No rt-media kernel driver or NPU/awnn dependency.
 *
 * Supports 1 or 2 cameras. Each camera gets its own RTSP stream (ch0, ch1).
 * If a camera fails to initialize, it is skipped without affecting the other.
 *
 * Usage: rtsp_stream -n <cameras> [per-cam options]
 *   -n <num>      Number of cameras (1 or 2, default: 1)
 *   -c<N> <dev>   VI device for camera N (default: 0, 1)
 *   -W<N> <w>     Width for camera N (default: 2560, 2104)
 *   -H<N> <h>     Height for camera N (default: 1440, 1560)
 *   -f<N> <fps>   Frame rate for camera N (default: 30)
 *   -b<N> <bps>   Bitrate for camera N (default: 2000000)
 *   -p <port>     RTSP port (default: 8554)
 *   -i <ip>       RTSP bind IP (default: 0.0.0.0)
 *
 * Examples:
 *   Single cam:  rtsp_stream -n 1 -c0 0 -W0 2104 -H0 1560
 *   Dual cam:    rtsp_stream -n 2 -i <device-ip>
 */

#include <sys/stat.h>
#include <fcntl.h>
#include <stdint.h>
#include <limits.h>
#include <signal.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/resource.h>

#include <include/media/mm_comm_vi.h>
#include <include/media/mm_comm_venc.h>
#include <include/media/mm_comm_rc.h>
#include <include/media/mpi_vi.h>
#include <include/media/mpi_isp.h>
#include <include/media/mpi_venc.h>
#include <include/media/mpi_sys.h>
#include <include/media/mpi_videoformat_conversion.h>
#include <libcedarc/include/vencoder.h>

#include "TinyServer.h"
#include "MediaStream.h"
#include <RTSPServer.hh>   /* full type: TinyServer.h only forward-declares */
#include "vendor/webrtc.h"
#include "recorder.h"
#include "snapshot.h"

#define MAX_CAMERAS 2

static volatile int g_running = 1;

/* -O 1: ve_online (encoder taps pipeline directly; FAE architecture
 * for the offline time-shared ISP — zero-copy, skips TDM first-frame
 * garbage that poisons the offline VENC, bench 2026-11-16).
 * -o<N> <0|1>: per-camera online override. Dual ONLINE (both cams
 * -O 1, no override) is board-proven 2026-11-23: both channels 30fps
 * at 2000x1488; the 2026-11-16 "bk-0 clobber" verdict was a symptom
 * of that era's TDM stream-on storm. Constraint that DOES hold: only
 * ONE online VENC channel may be DestroyChn'd at exit — the second
 * destroy use-after-frees in libvencoder (see deinit_all_cameras).
 * The -o<N> 0 override stays for a one-online fallback. */
static int ve_online = 0;
static int cam_ve_online[MAX_CAMERAS] = {-1, -1};  /* -1: follow ve_online */
/* RTSP path overrides ("-N <name>" cam0, "-M <name>" cam1): default ch%d */
static const char *stream_name_override;
static const char *stream_name1_override;
static char stream_names[MAX_CAMERAS][32];
/* Digest auth ("-A <pass>"): one shared password, fixed username "user" */
static char auth_pass[33];
/* WebRTC sinks: "-w0 <port>" / "-w1 <port>" (0 = off), one per camera */
static int webrtc_port[2];
/* Record sink: "-r <dir>" (session dir) + "-R <segment_s>" + "-I <cam
 * mask>" (which cameras record; a dual process must not record the riding
 * ch0) + the session's audio mode from the shared 4-slot capture:
 * "-E <0|1>" = AAC track inside every MP4, "-Q <0|1>" = the separate
 * <dir>/audio.wav (all four slots). One MP4 per recorded camera. */
static const char *record_dir;
static int record_seg_s = 60;
static int record_mask = 3;
static int record_audio = 0;      /* -E: AAC track in the MP4 */
static int record_wav = 0;        /* -Q: 4-slot WAV beside the MP4s */
static int record_mics = 0;       /* -m: codec "Mic Mask" of the capture */
static int record_gain = INT_MIN; /* -g: record gain in dB */
static int g_wav = 0;             /* the WAV sidecar is open */
static struct recorder *g_rec[2] = {NULL, NULL};
/* sinks off per camera (the thermal policy's "no streaming" level): the
 * encoder and any recording carry on, nothing is sent to viewers; set at
 * start with -z <mask> or at runtime with "P" / cleared with "Q" */
static volatile int g_sink_paused[2];
/* On-demand secondary-VIPP JPEG capture per camera (live photo + per-segment
 * MP4 thumbnails). Zero idle bandwidth: vipp8 (cam0) / vipp9 (cam1) only open
 * for the single frame being grabbed, then close immediately. */
static int snapshot_enable = 1;   /* -j 0 disables on-demand secondary VIPP */
static const int snap_vipps[MAX_CAMERAS] = { 8, 9 };
static pthread_mutex_t g_snap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_thumb_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_thumb_path[2][256];
static int g_thumb_seg_done[2] = { -1, -1 };
static const char *photo_thumb_out = NULL;
#define SNAP_REQ "/tmp/rg-snap-%d"
#define SNAP_OK "/tmp/rg-snap-%d.ok"




static void signal_handler(int sig) {
    g_running = 0;
}

static TinyServer *g_server = nullptr;

/* Per-camera state */
typedef struct {
    int vi_dev;
    int width;
    int height;
    int fps;
    int bitrate;
    int rotate;        /* VE encode rotation: 0 or 180 */
    int ev_bias;       /* ISP AE exposure-bias index [1,8], 4 ~= neutral */
    int brightness;    /* ISP brightness [0,512]; -1 = leave default */
    int saturation;    /* ISP saturation [0,768], 256 = neutral; -1 = default */
    int nr2d;           /* ISP 2D denoise strength [0,100]; -1 = gain-linked default */
    int nr3d;           /* ISP 3D temporal NR strength [0,100]; -1 = gain-linked default */
    int contrast;       /* ISP contrast [0,512], 256 = neutral; -1 = default */
    int sharpness;      /* ISP sharpness [1,4095]; -1 = default */
    int use_cur_win;   /* 1 = keep the sensor's current win, VI scaler brings it to WxH */
    int isp_dev;
    int active;         /* 1 if camera initialized successfully */
    VencHeaderData sps_pps;
    MediaStream *stream;
} camera_ctx_t;

static camera_ctx_t g_cam[MAX_CAMERAS] = {
    { 0, 2000, 1488, 30, 2000000, 0, 4, -1, -1, -1, -1, -1, -1, 0, 0, 0, {0}, nullptr }, /* Cam0: SC1220IOT V2H2, vinc00/CSI0/ISP0 */
    { 1, 2000, 1488, 30, 2000000, 0, 4, -1, -1, -1, -1, -1, -1, 0, 0, 0, {0}, nullptr }, /* Cam1: SC1220IOT via PY32, vinc01/CSI1/ISP1 */
};

static unsigned long cam_frames[MAX_CAMERAS];
static unsigned long cam_bytes[MAX_CAMERAS];

/* PLI from a WebRTC viewer → force an IDR so the stream resyncs within
 * one frame instead of waiting out the GOP */
static void webrtc_force_idr_0(void)
{
    if (g_cam[0].active)
        AW_MPI_VENC_RequestIDR(0, 1);
}

static void webrtc_force_idr_1(void)
{
    if (g_cam[1].active)
        AW_MPI_VENC_RequestIDR(1, 1);
}

/* Live snapshot & per-segment thumbnail worker:
 * - /tmp/rg-snap-<cam>: "<path> [w h quality]" -> replies
 *   "<path> <bytes> <w> <h>" or "ERR <why>" to /tmp/rg-snap-<cam>.ok
 * - g_thumb_path[cam]: async full-res thumbnail per MP4 segment (<dir>/<base>-NNN.jpg)
 * Serialized by g_snap_lock so cam0/cam1 never contend on secondary VIPP/VENC. */
static void *snap_req_thread(void *arg)
{
    (void)arg;
    char req[64], ok[72], line[512];
    while (g_running) {
        for (int cam = 0; cam < MAX_CAMERAS; cam++) {
            snprintf(req, sizeof(req), SNAP_REQ, cam);
            snprintf(ok, sizeof(ok), SNAP_OK, cam);
            FILE *f = fopen(req, "r");
            if (!f)
                continue;
            int got = fgets(line, sizeof(line), f) != NULL;
            fclose(f);
            unlink(req);
            if (!got)
                continue;
            line[strcspn(line, "\r\n")] = 0;
            char out_path[256] = {0};
            int rw = 0, rh = 0, rq = 85;
            int ntok = sscanf(line, "%255s %d %d %d", out_path, &rw, &rh, &rq);
            if (ntok < 1 || !out_path[0] || !g_cam[cam].active || snap_vipps[cam] < 0) {
                FILE *o = fopen(ok, "w");
                if (o) { fprintf(o, "ERR no-snapshot-channel\n"); fclose(o); }
                continue;
            }
            if (rw <= 0 || rw > g_cam[cam].width) rw = g_cam[cam].width;
            if (rh <= 0 || rh > g_cam[cam].height) rh = g_cam[cam].height;
            rw &= ~1;
            rh &= ~1;
            if (rq < 10 || rq > 99) rq = 85;

            pthread_mutex_lock(&g_snap_lock);
            int n = snapshot_grab_live(cam, snap_vipps[cam], rw, rh, rq,
                                       2 + cam, out_path);
            pthread_mutex_unlock(&g_snap_lock);

            FILE *o = fopen(ok, "w");
            if (o) {
                if (n < 0)
                    fprintf(o, "ERR grab-failed\n");
                else
                    fprintf(o, "%s %d %d %d\n", out_path, n, rw, rh);
                fclose(o);
            }
        }
        for (int cam = 0; cam < MAX_CAMERAS; cam++) {
            char tp[256] = {0};
            pthread_mutex_lock(&g_thumb_lock);
            if (g_thumb_path[cam][0]) {
                snprintf(tp, sizeof(tp), "%s", g_thumb_path[cam]);
                g_thumb_path[cam][0] = 0;
            }
            pthread_mutex_unlock(&g_thumb_lock);
            if (tp[0] && g_cam[cam].active && snap_vipps[cam] >= 0) {
                pthread_mutex_lock(&g_snap_lock);
                snapshot_grab_live(cam, snap_vipps[cam],
                                   g_cam[cam].width, g_cam[cam].height, 75,
                                   2 + cam, tp);
                pthread_mutex_unlock(&g_snap_lock);
            }
        }
        usleep(100 * 1000);
    }
    return NULL;
}

/* Live ISP tuning: poll /tmp/isp_ctrl for "S|C|P|D|T|B <value>" lines and
 * apply the runtime Set APIs — no stream restart needed (bench 2026-09-20). */
static void *isp_ctrl_thread(void *arg)
{
    (void)arg;
    char line[64];
    int nr2d_last = -1, nr3d_last = -1, tick = 0;
    while (g_running) {
        FILE *f = fopen("/tmp/isp_ctrl", "r");
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                char k; int v;
                if (sscanf(line, " %c %d", &k, &v) == 2 && g_cam[0].active) {
                    ISP_DEV isp = g_cam[0].isp_dev;
                    switch (k) {
                    case 'S': AW_MPI_ISP_SetSaturation(isp, v); break;
                    case 'C': AW_MPI_ISP_SetContrast(isp, v); break;
                    case 'P': AW_MPI_ISP_SetSharpness(isp, v); break;
                    case 'D': AW_MPI_ISP_SetNRAttr(isp, v); nr2d_last = v; break;
                    case 'T': AW_MPI_ISP_Set3NRAttr(isp, v); nr3d_last = v; break;
                    case 'B': AW_MPI_ISP_SetBrightness(isp, v); break;
                    }
                    fprintf(stderr, "isp_ctrl: %c -> %d\n", k, v);
                }
            }
            fclose(f);
            unlink("/tmp/isp_ctrl");
        }
        /* re-assert manual NR every ~2s: the gain-linked strength tables
         * overwrite the manual value on gain-group changes */
        if (++tick >= 4) {
            tick = 0;
            if (g_cam[0].active) {
                if (nr3d_last >= 0)
                    AW_MPI_ISP_Set3NRAttr(g_cam[0].isp_dev, nr3d_last);
                if (nr2d_last >= 0)
                    AW_MPI_ISP_SetNRAttr(g_cam[0].isp_dev, nr2d_last);
            }
        }
        usleep(500000);
    }
    return NULL;
}


/* Runtime record control: camerad drops "R <pid> <cammask> <seg_s> <audio> <dir> [mics gain]"
 * (start; audio 0 = none, 1 = AAC in the MP4s, 2 = the 4-slot WAV; the
 * optional mics = codec "Mic Mask" and gain in dB select the microphones),
 * "S <pid>" (stop), "B <pid> <cammask> <bitrate>" (bitrate of running
 * channels) or "P" / "Q <pid> <cammask>" (sinks off / on) into
 * /tmp/rg_rec_ctrl. The capture loop applies it between frames (it owns
 * g_rec[], the WAV and the encoders) and answers in /tmp/rg_rec_ack. The
 * pid keeps a second solo process from recording. */
#define REC_CTRL "/tmp/rg_rec_ctrl"
#define REC_ACK "/tmp/rg_rec_ack"
static char g_rec_cmd[256];
static pthread_mutex_t g_rec_cmd_lock = PTHREAD_MUTEX_INITIALIZER;

static void *rec_ctrl_thread(void *arg)
{
    (void)arg;
    while (g_running) {
        int fd = open(REC_CTRL, O_RDONLY);
        if (fd >= 0) {
            unlink(REC_CTRL);       /* ours now: no race with the next command */
            FILE *f = fdopen(fd, "r");
            if (f) {
                char line[256];
                if (fgets(line, sizeof(line), f)) {
                    pthread_mutex_lock(&g_rec_cmd_lock);
                    snprintf(g_rec_cmd, sizeof(g_rec_cmd), "%s", line);
                    pthread_mutex_unlock(&g_rec_cmd_lock);
                }
                fclose(f);
            } else
                close(fd);
        }
        usleep(50 * 1000);
    }
    return NULL;
}

static void rec_ctrl_service(void)
{
    char line[256];
    pthread_mutex_lock(&g_rec_cmd_lock);
    if (!g_rec_cmd[0]) {
        pthread_mutex_unlock(&g_rec_cmd_lock);
        return;
    }
    memcpy(line, g_rec_cmd, sizeof(line));
    g_rec_cmd[0] = 0;
    pthread_mutex_unlock(&g_rec_cmd_lock);

    char op = 0, dir[160] = "", out[64];
    long pid = 0;
    int mask = 0, seg = 0, audio = 0;
    int n = sscanf(line, " %c %ld %d %d %d %159s", &op, &pid, &mask, &seg, &audio, dir);
    if (n < 2 || pid != (long)getpid())
        return;                     /* addressed to another process */
    if (op == 'R' && n == 6) {
        int opened = 0, k = 0, mics = 0, gain = INT_MIN;

        if (audio) {
            k = sscanf(line, " %*c %*d %*d %*d %*d %*s %d %d", &mics, &gain);
            if ((k >= 1 && (mics < 1 || mics > 7)) ||
                (k >= 2 && (gain < -30 || gain > 30)))
                k = -1;             /* a selection out of range is refused */
        }
        if (k < 0) {
            snprintf(out, sizeof(out), "E bad");
            goto ack;
        }
        if (audio && rec_audio_configure(k >= 1 ? mics : 0, k >= 2 ? gain : INT_MIN) != 0) {
            snprintf(out, sizeof(out), "E mics");
            goto ack;
        }
        if (audio == 2) {           /* separate mode: all four slots, no AAC */
            g_wav = rec_audio_wav_open(dir) == 0;
            opened += g_wav;
        }
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (!(mask & (1 << i)) || !g_cam[i].active || g_rec[i])
                continue;
            g_rec[i] = recorder_open(i, dir, g_cam[i].width, g_cam[i].height,
                                     g_cam[i].fps, i, seg, audio == 1);
            if (g_rec[i]) {
                recorder_set_headers(g_rec[i], &g_cam[i].sps_pps);
                printf("  Record cam%d: %s (seg %ds, audio %d mics 0x%x gain %d), runtime\n",
                       i, dir, seg, audio, k >= 1 ? mics : 0, k >= 2 ? gain : 0);
                opened++;
            }
        }
        snprintf(out, sizeof(out), "R %d", opened);
    } else if (op == 'S') {
        long long bytes = 0;
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (!g_rec[i])
                continue;
            struct recorder *r = g_rec[i];
            g_rec[i] = NULL;        /* the loop stops feeding before the seal */
            bytes += recorder_close(r);
        }
        if (g_wav) {
            g_wav = 0;
            rec_audio_wav_close();
        }
        snprintf(out, sizeof(out), "S %lld", bytes);
    } else if (op == 'B' && n >= 4) {
        /* the encoder is reconfigured in place: SetChnAttr takes a
         * running channel, so the stream and any recording carry on */
        int changed = 0;
        for (int i = 0; i < MAX_CAMERAS; i++) {
            VENC_CHN_ATTR_S attr;
            if (!(mask & (1 << i)) || !g_cam[i].active)
                continue;
            if (AW_MPI_VENC_GetChnAttr(i, &attr) != SUCCESS) {
                fprintf(stderr, "WARN: GetChnAttr(cam%d) failed\n", i);
                continue;
            }
            if (attr.RcAttr.mRcMode != VENC_RC_MODE_H264CBR) {
                fprintf(stderr, "WARN: cam%d is not H264CBR, bitrate left alone\n", i);
                continue;
            }
            attr.RcAttr.mAttrH264Cbr.mBitRate = seg;
            if (AW_MPI_VENC_SetChnAttr(i, &attr) != SUCCESS) {
                fprintf(stderr, "WARN: SetChnAttr(cam%d, %d bps) failed\n", i, seg);
                continue;
            }
            g_cam[i].bitrate = seg;
            changed |= 1 << i;
            printf("  Bitrate cam%d: %d bps (runtime)\n", i, seg);
        }
        snprintf(out, sizeof(out), "B %d", changed);
    } else if ((op == 'P' || op == 'Q') && n >= 3) {
        /* sinks off / on for the cameras in mask; the reply is what is
         * paused now */
        int now = 0;
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (mask & (1 << i))
                g_sink_paused[i] = op == 'P';
            now |= g_sink_paused[i] << i;
        }
        printf("  Sinks %s: mask 0x%x\n", op == 'P' ? "off" : "on", mask);
        snprintf(out, sizeof(out), "%c %d", op, now);
    } else
        snprintf(out, sizeof(out), "E bad");
ack:
    FILE *a = fopen(REC_ACK, "w");
    if (a) {
        fputs(out, a);
        fclose(a);
    }
}

/* Raw RTP/UDP unicast pusher (-U <viewer_ip:port>): bypasses the
 * TinyServer RTSP stack entirely (its UDP SETUP path is broken in the
 * vendor blob and its DESCRIBE waits a full IDR interval — VLC's 5s
 * timeout dies there; bench 2026-10-12). Frames tap the same encoder
 * output as the fifo; H264 NALs >MTU are FU-A fragmented per RFC 6184.
 * Viewer: vlc rtp://@:PORT — no RTSP, no handshake, pure UDP. */
static int g_rtp_sock = -1;
static struct sockaddr_in g_rtp_dst;
static unsigned g_rtp_seq = 0;
static unsigned g_rtp_ssrc = 0x1e5a2c31;
static unsigned g_rtp_ts = 0;

static void rtp_udp_send(const unsigned char *frame, unsigned len, uint64_t pts_us)
{
    if (g_rtp_sock < 0 || !frame || len < 5)
        return;

    /* 1. parse annex-B into a NAL list */
    static const unsigned char *nals[64];
    static unsigned nalLens[64];
    int nNals = 0;
    const unsigned char *p = frame, *end = frame + len;
    while (p < end && nNals < 64) {
        while (p + 3 < end && !(p[0] == 0 && p[1] == 0 && p[2] == 1) &&
               !(p + 4 <= end && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1))
            p++;
        if (p + 3 >= end)
            break;
        const unsigned char *nal;
        if (p[2] == 1) { nal = p + 3; p += 3; }
        else           { nal = p + 4; p += 4; }
        const unsigned char *q = p;
        while (q + 3 < end && !(q[0] == 0 && q[1] == 0 && (q[2] == 1 ||
               (q[2] == 0 && q + 4 <= end && q[3] == 1))))
            q++;
        if (q + 3 >= end) q = end;
        nals[nNals] = p;
        nalLens[nNals] = (unsigned)(q - p);
        nNals++;
        p = q;
    }
    if (nNals == 0)
        return;

    /* 2. packetize: single NAL or FU-A (RFC 6184) */
    unsigned char pkt[1500];
    unsigned ts = (unsigned)(pts_us / 1000 * 90); /* 90 kHz */
    for (int i = 0; i < nNals; i++) {
        const unsigned char *nal = nals[i];
        unsigned nlen = nalLens[i];
        if (nlen == 0)
            continue;
        int last = (i == nNals - 1);
        unsigned char pt = 96;
        if (nlen <= 1400 - 12) {
            pkt[0] = 0x80;
            pkt[1] = pt | (last ? 0x80 : 0);
            pkt[2] = (unsigned char)(g_rtp_seq >> 8); pkt[3] = (unsigned char)g_rtp_seq;
            pkt[4] = (unsigned char)(ts >> 24); pkt[5] = (unsigned char)(ts >> 16);
            pkt[6] = (unsigned char)(ts >> 8);  pkt[7] = (unsigned char)ts;
            pkt[8] = (unsigned char)(g_rtp_ssrc >> 24); pkt[9] = (unsigned char)(g_rtp_ssrc >> 16);
            pkt[10] = (unsigned char)(g_rtp_ssrc >> 8); pkt[11] = (unsigned char)g_rtp_ssrc;
            memcpy(pkt + 12, nal, nlen);
            sendto(g_rtp_sock, pkt, 12 + nlen, 0,
                   (struct sockaddr *)&g_rtp_dst, sizeof(g_rtp_dst));
            g_rtp_seq++;
        } else {
            unsigned char nir = nal[0];
            unsigned char fuInd = (unsigned char)((nir & 0xe0) | 28);
            unsigned char fuHdr = 0x80; /* start */
            const unsigned char *rem = nal + 1;
            unsigned remaining = nlen - 1;
            while (remaining > 0) {
                unsigned chunk = remaining > 1400 - 14 ? (unsigned)(1400 - 14) : remaining;
                if (chunk == remaining) fuHdr |= 0x40; /* end */
                pkt[0] = 0x80;
                pkt[1] = pt | (last ? 0x80 : 0);
                pkt[2] = (unsigned char)(g_rtp_seq >> 8); pkt[3] = (unsigned char)g_rtp_seq;
                pkt[4] = (unsigned char)(ts >> 24); pkt[5] = (unsigned char)(ts >> 16);
                pkt[6] = (unsigned char)(ts >> 8);  pkt[7] = (unsigned char)ts;
                pkt[8] = (unsigned char)(g_rtp_ssrc >> 24); pkt[9] = (unsigned char)(g_rtp_ssrc >> 16);
                pkt[10] = (unsigned char)(g_rtp_ssrc >> 8); pkt[11] = (unsigned char)g_rtp_ssrc;
                pkt[12] = fuInd;
                pkt[13] = fuHdr;
                memcpy(pkt + 14, rem, chunk);
                sendto(g_rtp_sock, pkt, 14 + chunk, 0,
                       (struct sockaddr *)&g_rtp_dst, sizeof(g_rtp_dst));
                g_rtp_seq++;
                rem += chunk;
                remaining -= chunk;
                fuHdr &= (unsigned char)~0x80;
            }
        }
    }
}

static int rtp_udp_init(const char *dst /* "ip:port" */)
{
    char ip[64];
    int port = 0;
    if (sscanf(dst, "%63[^:]:%d", ip, &port) != 2 || port <= 0 || port > 65535) {
        fprintf(stderr, "-U: bad target '%s' (want ip:port)\n", dst);
        return -1;
    }
    g_rtp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_rtp_sock < 0) { perror("rtp socket"); return -1; }
    memset(&g_rtp_dst, 0, sizeof(g_rtp_dst));
    g_rtp_dst.sin_family = AF_INET;
    g_rtp_dst.sin_port = htons(port);
    g_rtp_dst.sin_addr.s_addr = inet_addr(ip);
    fprintf(stderr, "rtp-udp: pushing H264 RTP to %s:%d (vlc rtp://@:%d)\n",
            ip, port, port);
    return 0;
}

/* Dedicated feeder thread for the WebRTC sink: the encoder loop only
 * enqueues; a 4-frame queue drops when the peer stalls (live, not
 * store-and-forward). This used to be the /tmp/h264.fifo tap — dead
 * since the C4 in-process merge. */
struct fifo_frame { unsigned char *d; unsigned int n; int cam; struct fifo_frame *next; };
static struct fifo_frame *g_fq_head, *g_fq_tail;
static int g_fq_len;
static pthread_mutex_t g_fq_lock = PTHREAD_MUTEX_INITIALIZER;

static void *webrtc_feed_task(void *arg);

static void webrtc_tap_init(void)
{
    pthread_t tid;
    pthread_create(&tid, NULL, webrtc_feed_task, NULL);
}

static void webrtc_tap_write_cam(int cam, const unsigned char *buf, unsigned int len)
{
    if (g_fq_len >= 8)
        return;
    struct fifo_frame *fr = (struct fifo_frame *)malloc(sizeof(*fr));
    if (!fr) return;
    fr->d = (unsigned char *)malloc(len);
    fr->n = len; fr->cam = cam; fr->next = NULL;
    if (!fr->d) { free(fr); return; }
    memcpy(fr->d, buf, len);
    pthread_mutex_lock(&g_fq_lock);
    if (g_fq_tail) g_fq_tail->next = fr; else g_fq_head = fr;
    g_fq_tail = fr; g_fq_len++;
    pthread_mutex_unlock(&g_fq_lock);
}

static void *webrtc_feed_task(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_fq_lock);
        struct fifo_frame *fr = g_fq_head;
        if (fr) { g_fq_head = fr->next; if (!g_fq_head) g_fq_tail = NULL; g_fq_len--; }
        pthread_mutex_unlock(&g_fq_lock);
        if (!fr) { usleep(5000); continue; }
        webrtc_feed(fr->cam, fr->d, fr->n);
        free(fr->d); free(fr);
    }
    return NULL;
}

static int get_isp_id(int vipp) {
    switch (vipp) {
    case 0: case 4: case 8: case 12: return 0;
    case 1: case 5: case 9: case 13: return 1;
    default: return 0;
    }
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n", prog);
    printf("  -S <idx>       Single camera mode: start only camera <idx> (0 or 1)\n");
    printf("  -n <num>       Number of cameras (1-2, default: 1, ignored if -S used)\n");
    printf("  -c<N> <dev>    VI device for camera N\n");
    printf("  -W<N> <w>      Width for camera N\n");
    printf("  -H<N> <h>      Height for camera N\n");
    printf("  -f<N> <fps>    Frame rate for camera N\n");
    printf("  -b<N> <bps>    Bitrate for camera N\n");
    printf("  -z <mask>      Start with the sinks of these cameras off (bit N = cam N)\n");
    printf("  -p <port>      RTSP port (default: 8554)\n");
    printf("  -E <0|1>      AAC audio track in the recorded MP4 (default 0)\n");
    printf("  -I <mask>     cameras allowed to record with -r (bit N = cam N)\n");
    printf("  -Q <0|1>      4-slot WAV beside the recordings (audio.timing too)\n");
    printf("  -m <mask>     Microphones of the recording: codec \"Mic Mask\" (bit 0 left, 1 right, 2 middle)\n");
    printf("  -g <dB>       Record gain, -30..30 (default: what the codec has)\n");
    printf("  -O <0|1>      ve_online global (VI+VENC direct path)\n");
    printf("  -o<N> <0|1>   per-camera online override (dual: one online + one\n");
    printf("                offline — two online registrations corrupt the VE\n");
    printf("                shared descriptor, bench 2026-11-16)\n");
    printf("  -U <ip:port>   Raw RTP/UDP unicast push (vlc rtp://@:PORT)\n");
    printf("  -i <ip>        RTSP bind IP (default: 0.0.0.0)\n");
}

/*
 * Initialize one camera: VI → ISP → VENC pipeline + RTSP stream.
 * Returns 0 on success, -1 on failure (camera marked inactive).
 */
static int init_camera(camera_ctx_t *cam, int idx, int port, const char *bind_ip) {
    int ret;
    char stream_name[32];

    printf("  Camera%d: VI dev %d, %dx%d @ %dfps, %dbps\n",
           idx, cam->vi_dev, cam->width, cam->height, cam->fps, cam->bitrate);

    /* Create RTSP stream */
    const char *ov = idx == 0 ? stream_name_override
                              : stream_name1_override;
    if (ov && ov[0])
        snprintf(stream_name, sizeof(stream_name), "%s", ov);
    else
        snprintf(stream_name, sizeof(stream_name), "ch%d", idx);
    /* TinyServer replaces a same-named stream and frees the earlier one's
     * session behind the back of its MediaStream: keep the names unique */
    for (int i = 0; i < idx; i++) {
        if (g_cam[i].active && !strcmp(stream_names[i], stream_name))
            snprintf(stream_name, sizeof(stream_name), "%.24s-%d", stream_name, idx);
    }
    snprintf(stream_names[idx], sizeof(stream_names[idx]), "%s", stream_name);
    MediaStream::MediaStreamAttr ms_attr;
    ms_attr.videoType = MediaStream::MediaStreamAttr::VIDEO_TYPE_H264;
    ms_attr.audioType = MediaStream::MediaStreamAttr::AUDIO_TYPE_INVALID;
    ms_attr.streamType = MediaStream::MediaStreamAttr::STREAM_TYPE_UNICAST;

    cam->stream = g_server->createMediaStream(stream_name, ms_attr);
    if (!cam->stream) {
        fprintf(stderr, "WARN: Failed to create RTSP stream for camera%d, skipping\n", idx);
        return -1;
    }
    cam->stream->setVideoFrameRate(cam->fps);

    /* Create VIPP */
    ret = AW_MPI_VI_CreateVipp(cam->vi_dev);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_VI_CreateVipp(%d) failed: %d, skipping camera%d\n",
                cam->vi_dev, ret, idx);
        return -1;
    }

    VI_ATTR_S vi_attr;
    memset(&vi_attr, 0, sizeof(vi_attr));
    vi_attr.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    vi_attr.memtype = V4L2_MEMORY_MMAP;
    vi_attr.format.pixelformat = map_PIXEL_FORMAT_E_to_V4L2_PIX_FMT(MM_PIXEL_FORMAT_YUV_AW_LBC_2_5X);
    vi_attr.format.field = V4L2_FIELD_NONE;
    vi_attr.format.colorspace = V4L2_COLORSPACE_REC709;
    vi_attr.format.width = cam->width;
    vi_attr.format.height = cam->height;
    vi_attr.fps = cam->fps;
    /* 0 = negotiate the sensor win to match WxH (crop modes); 1 = keep
     * the sensor's current win (default 2000x1500 full FOV) and let the
     * VI scaler downscale — full-FOV 1080p/720p at the cost of running
     * the sensor/MIPI at full rate. */
    vi_attr.use_current_win = cam->use_cur_win;
    vi_attr.wdr_mode = 0;
    int cam_online = cam_ve_online[idx] >= 0 ? cam_ve_online[idx] : ve_online;
    vi_attr.nbufs = cam_online ? 1 : 3; /* online BK_ONE_BUFFER uses 1; offline VIPP needs 3 */
    vi_attr.nplanes = 2;
    vi_attr.drop_frame_num = 0;
    /* -O 1 = FAE architecture: ISP offline (TDM time-share) + VENC
     * online (direct pipeline tap, zero-copy). Skips the TDM first-frame
     * garbage that poisons the offline VENC (bench 2026-11-16).
     * Per-cam -o<N>: in dual only ONE channel may go online (see the
     * cam_ve_online comment above); the offline camera needs the normal
     * 3-buffer VIPP queue. */
    vi_attr.mOnlineEnable = cam_online;
    /* share-buf 1 = the multi_CDR_demo recorder value (kernel forces
     * video<n> online buffer count to 1 in TDM mode anyway) */
    vi_attr.mOnlineShareBufNum = (dma_buffer_num)1;

    ret = AW_MPI_VI_SetVippAttr(cam->vi_dev, &vi_attr);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_VI_SetVippAttr failed for camera%d: %d\n", idx, ret);
        AW_MPI_VI_DestroyVipp(cam->vi_dev);
        return -1;
    }

    /* Start ISP — Init_* knobs must precede Run: EV bias lifts the AE
     * target (default converges ~luma 92 which reads dark) and the
     * 50 Hz flicker mode is the proper anti-banding (better than the
     * sensor-side 20ms exposure cap alone). */
    cam->isp_dev = get_isp_id(cam->vi_dev);
    AW_MPI_ISP_Init_AE_SetExposureBias(cam->isp_dev, cam->ev_bias);
    AW_MPI_ISP_Init_SetFlicker(cam->isp_dev, 1); /* 50 Hz mains */
    /* Brightness lift for the night ceiling: once the AE rails at max
     * exposure + gain, EV bias saturates too — only the tone curve can
     * brighten the image, at zero noise cost. */
    if (cam->brightness >= 0)
        AW_MPI_ISP_Init_SetBrightness(cam->isp_dev, cam->brightness);
    if (cam->saturation >= 0)
        AW_MPI_ISP_Init_SetSaturation(cam->isp_dev, cam->saturation);
    if (cam->contrast >= 0)
        AW_MPI_ISP_Init_SetContrast(cam->isp_dev, cam->contrast);
    if (cam->sharpness >= 0)
        AW_MPI_ISP_Init_SetSharpness(cam->isp_dev, cam->sharpness);
    ret = AW_MPI_ISP_Run(cam->isp_dev);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_ISP_Run(%d) failed for camera%d: %d\n",
                cam->isp_dev, idx, ret);
    }

    /* Create virtual channel */
    ret = AW_MPI_VI_CreateVirChn(cam->vi_dev, 0, NULL);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_VI_CreateVirChn failed for camera%d: %d\n", idx, ret);
        AW_MPI_ISP_Stop(cam->isp_dev);
        AW_MPI_VI_DestroyVipp(cam->vi_dev);
        return -1;
    }

    ret = AW_MPI_VI_EnableVipp(cam->vi_dev);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_VI_EnableVipp failed for camera%d: %d\n", idx, ret);
        AW_MPI_VI_DestroyVirChn(cam->vi_dev, 0);
        AW_MPI_ISP_Stop(cam->isp_dev);
        AW_MPI_VI_DestroyVipp(cam->vi_dev);
        return -1;
    }

    /* Create VENC channel (use camera index as VENC channel) */
    VENC_CHN ve_chn = idx;
    VENC_CHN_ATTR_S venc_chn_attr;
    memset(&venc_chn_attr, 0, sizeof(venc_chn_attr));

    venc_chn_attr.VeAttr.Type = PT_H264;
    venc_chn_attr.VeAttr.mVippID = cam->vi_dev;
    venc_chn_attr.VeAttr.SrcPicWidth = cam->width;
    venc_chn_attr.VeAttr.SrcPicHeight = cam->height;
    venc_chn_attr.VeAttr.Field = VIDEO_FIELD_FRAME;
    venc_chn_attr.VeAttr.PixelFormat = MM_PIXEL_FORMAT_YUV_AW_LBC_2_5X;
    /* FAE architecture: ISP offline (TDM time-share) + VENC online.
     * BOTH sides must be set — VI side (vi_attr.mOnlineEnable) tells the
     * kernel to share pipeline buffers; VENC side (VeAttr.mOnlineEnable)
     * tells the encoder component to receive directly instead of polling
     * the offline buffer queue. Without the VENC side the encoder waits
     * for a queue that never fills → deadlock (bench 2026-11-16). */
    venc_chn_attr.VeAttr.mOnlineEnable = cam_online;
    /* NOTE: mMultiSensorOnlineEnable stays 0 — it is ONLY for the DMA-stitch
     * scene (two sensors merged into one frame, sample_vi2venc2muxer sets it
     * exclusively under eStitchMode > DMA_STITCH_NONE). For two independent
     * VIPP+VENC channels it misconfigures the encoder (bench 2026-11-16:
     * VEncChn1 SIGSEGV in E214_H264GetVcs with it set even after the MIPI
     * mux fix). Dual independent online works with per-channel mOnlineEnable
     * + distinct mVippID only. */
    /* LBC input cannot be VE-rotated; rotate=0, orientation handled later. */
    venc_chn_attr.VeAttr.Rotate = (cam->rotate == 180) ? ROTATE_180 : ROTATE_NONE;
    venc_chn_attr.VeAttr.mVeRecRefBufReduceEnable = 0;

    venc_chn_attr.VeAttr.AttrH264e.Profile = 1;
    venc_chn_attr.VeAttr.AttrH264e.bByFrame = TRUE;
    venc_chn_attr.VeAttr.AttrH264e.PicWidth = cam->width;
    venc_chn_attr.VeAttr.AttrH264e.PicHeight = cam->height;
    venc_chn_attr.VeAttr.AttrH264e.mLevel = H264_LEVEL_41;
    venc_chn_attr.VeAttr.AttrH264e.mbPIntraEnable = TRUE;
    venc_chn_attr.VeAttr.AttrH264e.mThreshSize = 200 * 1024;
    venc_chn_attr.VeAttr.AttrH264e.BufSize = 1 * 1024 * 1024;

    venc_chn_attr.RcAttr.mRcMode = VENC_RC_MODE_H264CBR;
    venc_chn_attr.RcAttr.mAttrH264Cbr.mBitRate = cam->bitrate;
    /* Src = real sensor rate; Dst = requested. The RC drops frames to
     * hit Dst — setting both to cam->fps (the old shape) controls
     * nothing: the encoder only mis-times its CBR math (measured: 15
     * requested, ~28 delivered). */
    venc_chn_attr.RcAttr.mAttrH264Cbr.mSrcFrmRate = 30;
    venc_chn_attr.RcAttr.mAttrH264Cbr.mDstFrmRate = cam->fps;

    /* 1-second natural GOP: a client joining mid-GOP used to wait for the
     * 10s forced-IDR keepalive before decoding cleanly (operator-measured
     * ~10s VLC startup, bench 2026-10-15). A 1s GOP syncs new viewers in
     * <=1s without RequestIDR stalls (the vendor blob stalls ~433ms per
     * forced IDR — see the keepalive comment in the main loop). */
    venc_chn_attr.GopAttr.mGopSize = cam->fps;

    ret = AW_MPI_VENC_CreateChn(ve_chn, &venc_chn_attr);
    /* CreateChn returns while the VEncChn0 worker thread is STILL
     * initializing asynchronously (vcsCreate inside the prebuilt
     * libvenc_common races any immediate Destroy from a failed Bind —
     * bench 2026-09-17 pVcsGloblaCxt NULL crash). Let it settle. */
    sleep(1);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_VENC_CreateChn(%d) failed for camera%d: %d\n",
                ve_chn, idx, ret);
        AW_MPI_VI_DisableVipp(cam->vi_dev);
        AW_MPI_VI_DestroyVirChn(cam->vi_dev, 0);
        AW_MPI_ISP_Stop(cam->isp_dev);
        AW_MPI_VI_DestroyVipp(cam->vi_dev);
        return -1;
    }

    VENC_RC_PARAM_S venc_rc_param;
    memset(&venc_rc_param, 0, sizeof(venc_rc_param));
    /* tighter QP window (bench 2026-09-18): min 10: below that the I-frames
     * blow past the encoder 512KB output pool (MediaBufferList
     * overflow, dropped frames); init 28 starts finer than the 35 default, and
     * capping max at 40 stops the ugly quantization that read as
     * blocky edges when the CBR budget tightens */
    venc_rc_param.ParamH264Cbr.mMaxQp = 34;   /* tighter quality window (bench 2026-09-20): the encoder rides the 23M budget finer */
    venc_rc_param.ParamH264Cbr.mMinQp = 20;   /* I-frame floor: QP14 IDRs hit 784KB on vivid/noisy high-gain frames and blow the 512KB output pool (bench 2026-09-20) */
    venc_rc_param.ParamH264Cbr.mMaxPqp = 34;
    venc_rc_param.ParamH264Cbr.mMinPqp = 10;
    venc_rc_param.ParamH264Cbr.mQpInit = 25;
    venc_rc_param.ParamH264Cbr.mbEnMbQpLimit = 1;
    AW_MPI_VENC_SetRcParam(ve_chn, &venc_rc_param);

    /* Bind VI → VENC */
    MPP_CHN_S vi_chn = {MOD_ID_VIU, cam->vi_dev, 0};
    MPP_CHN_S venc_bind = {MOD_ID_VENC, 0, ve_chn};
    ret = AW_MPI_SYS_Bind(&vi_chn, &venc_bind);
    if (ret != SUCCESS) {
        fprintf(stderr, "WARN: AW_MPI_SYS_Bind failed for camera%d: %d\n", idx, ret);
        sleep(1);  /* let the VEncChn worker finish init before teardown */
        AW_MPI_VENC_DestroyChn(ve_chn);
        AW_MPI_VI_DisableVipp(cam->vi_dev);
        AW_MPI_VI_DestroyVirChn(cam->vi_dev, 0);
        AW_MPI_ISP_Stop(cam->isp_dev);
        AW_MPI_VI_DestroyVipp(cam->vi_dev);
        return -1;
    }

    cam->active = 1;
    printf("  Camera%d: built → rtsp://%s:%d/%s\n", idx, bind_ip, port,
           stream_name);
    return 0;
}

/* Phase 2 — start streaming. sample_multi_CDR_demo builds EVERY VI+VENC+bind
 * first and only then StartRecvPic's all channels: VencInit of ch1 while ch0
 * is mid-encode corrupts the shared VE online context (bench 2026-11-16:
 * VEncChn1 SIGSEGV in E214_H264GetVcs ~1s after ch1 stream-on when ch0 was
 * already encoding). Never interleave build and start across cameras. */
static void start_camera(camera_ctx_t *cam, int idx)
{
    VENC_CHN ve_chn = idx;

    AW_MPI_VI_EnableVirChn(cam->vi_dev, 0);
    /* Per-camera VENC start delay in dual OFFLINE path only: TDM RX1's
     * first frame is garbage (geometry transient) and feeding it to the
     * encoder corrupts VEncChn1 (SIGSEGV in E214_H264GetVcs). Applies
     * whenever camera-1 takes the offline queue (global offline mode OR
     * the dual one-online+one-offline config). */
    int cam_online = cam_ve_online[idx] >= 0 ? cam_ve_online[idx] : ve_online;
    if (idx == 1 && !cam_online)
        usleep(1000000);  /* 1s: flush TDM RX1 garbage before VENC */
    AW_MPI_VENC_StartRecvPic(ve_chn);
    AW_MPI_VENC_GetH264SpsPpsInfo(ve_chn, &cam->sps_pps);

    /* Feed the SPS/PPS to the MediaStream as a HEADER frame FIRST: its
     * saveHeaderInfo() populates TinySource's parameter-set cache, which
     * the (shadowed) sdpLines() serves DESCRIBEs from — instant instead
     * of the base class's full-IDR-interval wait (bench 2026-10-12). */
    if (cam->stream && cam->sps_pps.nLength > 0 && cam->sps_pps.pBuffer)
        cam->stream->appendVideoData((unsigned char *)cam->sps_pps.pBuffer,
                                     cam->sps_pps.nLength, 0,
                                     MediaStream::FRAME_DATA_TYPE_HEADER);
}

/* Teardown is TWO-PHASE for dual online: every VENC channel (and its
 * online registration) must be destroyed BEFORE the first VI/ISP is
 * stopped — tearing cam0 fully down (VENC+VI) while cam1's VENC still
 * holds an online registration segfaults in the shared VE teardown
 * (bench 2026-11-23, exit 139 between video0/video1 close). */
static pthread_mutex_t venc_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;

static void deinit_venc(camera_ctx_t *cam, int idx) {
    if (!cam->active) return;
    VENC_CHN ve_chn = idx;
    MPP_CHN_S vi_chn = {MOD_ID_VIU, cam->vi_dev, 0};
    MPP_CHN_S venc_bind = {MOD_ID_VENC, 0, ve_chn};
    AW_MPI_VENC_StopRecvPic(ve_chn);
    AW_MPI_VI_DisableVirChn(cam->vi_dev, 0);
    AW_MPI_SYS_UnBind(&vi_chn, &venc_bind);
    AW_MPI_VENC_DestroyChn(ve_chn);
}

static void deinit_vi(camera_ctx_t *cam, int idx) {
    (void)idx;
    if (!cam->active) return;
    AW_MPI_VI_DestroyVirChn(cam->vi_dev, 0);
    AW_MPI_ISP_Stop(cam->isp_dev);
    AW_MPI_VI_DisableVipp(cam->vi_dev);
    AW_MPI_VI_DestroyVipp(cam->vi_dev);
    cam->active = 0;
}

static void deinit_camera(camera_ctx_t *cam, int idx) {
    if (!cam->active) return;

    /* Lifecycle hardening (bench 2026-09-17): the prebuilt libvenc_common
     * keeps ONE global VeCoreScheduler singleton (pVcsGloblaCxt) — a
     * vcsDestroy that races another channel's vcsCreate NULLs it and the
     * in-flight init segfaults at pVcsGloblaCxt+0x360. Serialize all
     * channel lifecycle transitions process-wide, and drop the ResetChn
     * between Stop and Destroy (it re-enters init paths against the
     * shared singleton for nothing — Destroy implies flush). */
    pthread_mutex_lock(&venc_lifecycle_lock);
    deinit_venc(cam, idx);
    deinit_vi(cam, idx);
    pthread_mutex_unlock(&venc_lifecycle_lock);
}

static void deinit_all_cameras(void) {
    pthread_mutex_lock(&venc_lifecycle_lock);
    for (int i = MAX_CAMERAS - 1; i >= 0; i--) {
        if (!g_cam[i].active)
            continue;
        deinit_venc(&g_cam[i], i);
        deinit_vi(&g_cam[i], i);
    }
    pthread_mutex_unlock(&venc_lifecycle_lock);
}

/* One streaming thread per camera: a shared sequential loop lets an
 * empty GetStream wait on one channel back the OTHER rx past its VIPP
 * buffers ("tdm0 rxN buffer full", frame loss under consumer load,
 * bench 2026-11-20). Each thread owns its VENC channel and its own
 * MediaStream; the webrtc tap queue is mutex-guarded. */
static int g_log_fd = -1;         /* log pump read end, -1 = none */

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Crash reporter: the log gets the faulting address and pc/ra (symbol
 * when the binary exports one) before the default handler ends us. */
static void crash_handler(int sig, siginfo_t *info, void *uc)
{
    ucontext_t *u = (ucontext_t *)uc;
    unsigned long pc = u->uc_mcontext.__gregs[REG_PC];
    unsigned long ra = u->uc_mcontext.__gregs[REG_RA];
    Dl_info a, b;
    fprintf(stderr, "CRASH: signal %d at %p, pc=%p", sig, info->si_addr, (void *)pc);
    if (dladdr((void *)pc, &a) && a.dli_fname)
        fprintf(stderr, " (%s+%lx %s)", a.dli_fname, pc - (unsigned long)a.dli_fbase,
                a.dli_sname ? a.dli_sname : "?");
    fprintf(stderr, ", ra=%p", (void *)ra);
    if (dladdr((void *)ra, &b) && b.dli_fname)
        fprintf(stderr, " (%s+%lx %s)", b.dli_fname, ra - (unsigned long)b.dli_fbase,
                b.dli_sname ? b.dli_sname : "?");
    fprintf(stderr, "\n");
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_crash_reporter(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

/* Log pump: an unbuffered log write can wait on flash for 100-450 ms,
 * and a one-buffer online encoder drops frames in that time. stdout and
 * stderr go into a pipe; this thread owns the blocking writes. */
static void *log_pump(void *arg)
{
    int out = (int)(intptr_t)arg;
    char buf[4096];
    ssize_t n;
    while ((n = read(g_log_fd, buf, sizeof(buf))) > 0) {
        ssize_t done = 0;
        while (done < n) {
            ssize_t k = write(out, buf + done, n - done);
            if (k <= 0)
                break;
            done += k;
        }
    }
    return NULL;
}

static void start_log_pump(void)
{
    int p[2];
    if (pipe(p) != 0)
        return;
    int out = dup(1);               /* where stdout was pointing */
    if (out < 0) { close(p[0]); close(p[1]); return; }
    dup2(p[1], 1);
    dup2(p[1], 2);
    close(p[1]);
    g_log_fd = p[0];
    pthread_t tid;
    if (pthread_create(&tid, NULL, log_pump, (void *)(intptr_t)out) != 0) {
        /* no pump: undo, logging stays synchronous rather than lost */
        dup2(out, 1); dup2(out, 2); close(p[0]); close(out); g_log_fd = -1;
    }
}

/* Bring-up watchdog: on this board a pipeline occasionally comes up
 * "built" but never delivers a frame (TDM rx locked in a per-frame-error
 * state at stream-on, or a VI that hangs libmpi) and nothing below the app
 * recovers it; a fresh process does. 5 s after the capture loop starts
 * with an active camera still at 0 frames: exit 42, and the launcher
 * (camerad) starts a new process instead of serving a dead channel.
 * _exit, not the cleanup: a wedged VI never answers DisableVipp and the
 * process then "recorded" frameless forever; nothing was encoded, so
 * there is nothing to seal. */
#define BRINGUP_WATCHDOG_S 5
static void *bringup_watchdog(void *arg)
{
    time_t t0 = *(time_t *)arg;

    while (g_running) {
        sleep(1);
        if (time(NULL) - t0 < BRINGUP_WATCHDOG_S)
            continue;
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (!g_cam[i].active || cam_frames[i])
                continue;   /* counters only grow: once a camera delivered it never trips */
            char msg[96];
            int n = snprintf(msg, sizeof(msg),
                             "camera%d: 0 frames %ds after start — bring-up wedged, exiting for retry\n",
                             i, BRINGUP_WATCHDOG_S);
            write(STDERR_FILENO, msg, n);   /* _exit flushes nothing */
            _exit(42);
        }
    }
    return NULL;
}

static int camera_stream_one(int i)
{
    int ret;

        VENC_CHN ve_chn = i;
        VENC_PACK_S venc_pack;
        VENC_STREAM_S venc_stream;
        memset(&venc_pack, 0, sizeof(venc_pack));
        memset(&venc_stream, 0, sizeof(venc_stream));
        venc_stream.mPackCount = 1;
        venc_stream.mpPack = &venc_pack;

        /* blocking wait is fine now: this thread owns the channel,
         * no other camera waits behind it */
        /* the encoder must hand out a frame every 33 ms; anything slower
         * is logged — it is the only place a stall shows before it
         * becomes a hole in the video */
        long long t0 = mono_ms();
        ret = AW_MPI_VENC_GetStream(ve_chn, &venc_stream, 100);
        long long t1 = mono_ms();
        if (t1 - t0 > 40)
            fprintf(stderr, "cam%d: GetStream %s after %lld ms\n", i,
                    ret == SUCCESS ? "late" : "TIMEOUT", t1 - t0);
        if (ret != SUCCESS) {
            return 0;;  /* timeout or error, try next camera */
        }

        /* Determine if I-frame */
        int is_iframe = (venc_stream.mpPack->mDataType.enH264EType == H264E_NALU_ISLICE) ? 1 : 0;

        /* Calculate total size */
        unsigned int data_len = venc_stream.mpPack->mLen0 +
                               venc_stream.mpPack->mLen1 +
                               venc_stream.mpPack->mLen2;
        unsigned int total_size = data_len;
        if (is_iframe && g_cam[i].sps_pps.nLength > 0) {
            total_size += g_cam[i].sps_pps.nLength;
        }

        if (total_size == 0) {
            AW_MPI_VENC_ReleaseStream(ve_chn, &venc_stream);
            return 0;
        }

        /* Allocate and copy */
        unsigned char *buf = (unsigned char *)malloc(total_size);
        if (!buf) {
            AW_MPI_VENC_ReleaseStream(ve_chn, &venc_stream);
            return 0;
        }

        unsigned int offset = 0;
        if (is_iframe && g_cam[i].sps_pps.nLength > 0 && g_cam[i].sps_pps.pBuffer) {
            memcpy(buf, g_cam[i].sps_pps.pBuffer, g_cam[i].sps_pps.nLength);
            offset += g_cam[i].sps_pps.nLength;
        }
        if (venc_stream.mpPack->mLen0 > 0 && venc_stream.mpPack->mpAddr0) {
            memcpy(buf + offset, venc_stream.mpPack->mpAddr0, venc_stream.mpPack->mLen0);
            offset += venc_stream.mpPack->mLen0;
        }
        if (venc_stream.mpPack->mLen1 > 0 && venc_stream.mpPack->mpAddr1) {
            memcpy(buf + offset, venc_stream.mpPack->mpAddr1, venc_stream.mpPack->mLen1);
            offset += venc_stream.mpPack->mLen1;
        }
        if (venc_stream.mpPack->mLen2 > 0 && venc_stream.mpPack->mpAddr2) {
            memcpy(buf + offset, venc_stream.mpPack->mpAddr2, venc_stream.mpPack->mLen2);
            offset += venc_stream.mpPack->mLen2;
        }

        /* record sink first: it takes the VENC_STREAM_S itself (before
         * ReleaseStream) and copies it into the recorder's queue — the
         * muxer runs on its own thread, so storage stalls never
         * back-pressure the other sinks */
        if (g_rec[i]) {
            recorder_feed(g_rec[i], &venc_stream, is_iframe);
            /* Queue segment thumbnail asynchronously once >=5 frames are flowing
             * in the current segment (avoids frame-1 bring-up race, never stalls
             * H264 capture, works for both startup -r and runtime R recording). */
            if (snapshot_enable && recorder_started(g_rec[i]) &&
                recorder_seg_frames(g_rec[i]) >= 5) {
                int seg_idx = recorder_segments(g_rec[i]) - 1;
                /* the first one waits for the encoders to settle: a JPEG channel
                 * created while H264 starts up takes seconds and starves it;
                 * short segments meet it halfway */
                int warm = g_cam[i].fps * 4;
                int seg_s = recorder_seg_seconds(g_rec[i]);
                if (seg_s > 0 && seg_s < 8)
                    warm = g_cam[i].fps * (seg_s / 2);
                if (seg_idx == 0 && cam_frames[i] < (unsigned long)warm)
                    seg_idx = -1;
                if (seg_idx >= 0 && seg_idx != g_thumb_seg_done[i]) {
                    g_thumb_seg_done[i] = seg_idx;
                    pthread_mutex_lock(&g_thumb_lock);
                    snprintf(g_thumb_path[i], sizeof(g_thumb_path[i]), "%s/%s-%03d.jpg",
                             recorder_dir(g_rec[i]), recorder_base(g_rec[i]), seg_idx);
                    pthread_mutex_unlock(&g_thumb_lock);
                }
            }
        } else {
            g_thumb_seg_done[i] = -1;
        }

        /* Send to RTSP, and tap the same frame for live consumers — unless
         * this camera's sinks are off (thermal): the frame is still
         * released and still counted below, so "frames flowing" stays true
         * for a recording that carries on without its preview */
        if (!g_sink_paused[i]) {
            g_cam[i].stream->appendVideoData(buf, offset,
                venc_stream.mpPack->mPTS,
                is_iframe ? MediaStream::FRAME_DATA_TYPE_I
                          : MediaStream::FRAME_DATA_TYPE_P);
            webrtc_tap_write_cam(i, buf, offset);
            rtp_udp_send(buf, offset, venc_stream.mpPack->mPTS);
        }
        free(buf);
        AW_MPI_VENC_ReleaseStream(ve_chn, &venc_stream);
        cam_frames[i]++;
        cam_bytes[i] += offset;
    return 0;
}

int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    start_log_pump();
    int num_cameras = 1;
    int single_cam = -1;   /* -1: start cameras 0..n-1; >=0: start only this camera */
    int photo_cam = -1, photo_quality = 85;
    const char *photo_out = NULL;
    int port = 8554;
    const char *bind_ip = "0.0.0.0";

    /* Parse options manually: -n, -p, -i, -S and per-cam -c<N> -W<N> -H<N> -f<N> -b<N>.
     * getopt_long only matches long options with "--", but the shell passes a
     * single dash (-c0), so a hand parser is more reliable. */
    for (int ai = 1; ai < argc; ai++) {
        const char *a = argv[ai];
        if (strcmp(a, "-n") == 0 && ai + 1 < argc) {
            num_cameras = atoi(argv[++ai]);
        } else if (strcmp(a, "-U") == 0 && ai + 1 < argc) {
            if (rtp_udp_init(argv[++ai]) < 0)
                return 1;
        } else if (strcmp(a, "-p") == 0 && ai + 1 < argc) {
            port = atoi(argv[++ai]);
        } else if (strcmp(a, "-i") == 0 && ai + 1 < argc) {
            bind_ip = argv[++ai];
        } else if (strcmp(a, "-O") == 0 && ai + 1 < argc) {
            ve_online = atoi(argv[++ai]);
        } else if (strcmp(a, "-S") == 0 && ai + 1 < argc) {
            single_cam = atoi(argv[++ai]);
        } else if (strcmp(a, "-N") == 0 && ai + 1 < argc) {
            stream_name_override = argv[++ai];
        } else if (strcmp(a, "-M") == 0 && ai + 1 < argc) {
            stream_name1_override = argv[++ai];
        } else if (strcmp(a, "-A") == 0 && ai + 1 < argc) {
            snprintf(auth_pass, sizeof(auth_pass), "%s", argv[++ai]);
        } else if (strcmp(a, "-w0") == 0 && ai + 1 < argc) {
            webrtc_port[0] = atoi(argv[++ai]);
        } else if (strcmp(a, "-w1") == 0 && ai + 1 < argc) {
            webrtc_port[1] = atoi(argv[++ai]);
        } else if (strcmp(a, "-r") == 0 && ai + 1 < argc) {
            record_dir = argv[++ai];
        } else if (strcmp(a, "-R") == 0 && ai + 1 < argc) {
            record_seg_s = atoi(argv[++ai]);
        } else if (strcmp(a, "-E") == 0 && ai + 1 < argc) {
            record_audio = atoi(argv[++ai]) ? 1 : 0;
        } else if (strcmp(a, "-I") == 0 && ai + 1 < argc) {
            record_mask = atoi(argv[++ai]) & 3;
        } else if (strcmp(a, "-Q") == 0 && ai + 1 < argc) {
            record_wav = atoi(argv[++ai]) ? 1 : 0;
        } else if (strcmp(a, "-m") == 0 && ai + 1 < argc) {
            record_mics = atoi(argv[++ai]);
        } else if (strcmp(a, "-g") == 0 && ai + 1 < argc) {
            record_gain = atoi(argv[++ai]);
        } else if (strcmp(a, "-j") == 0 && ai + 1 < argc) {
            snapshot_enable = atoi(argv[++ai]);
        } else if (strcmp(a, "-J") == 0 && ai + 2 < argc) {
            photo_cam = atoi(argv[++ai]);
            photo_out = argv[++ai];
        } else if (strcmp(a, "-q") == 0 && ai + 1 < argc) {
            photo_quality = atoi(argv[++ai]);
        } else if (strcmp(a, "-t") == 0 && ai + 1 < argc) {
            photo_thumb_out = argv[++ai];
        } else if (strcmp(a, "-z") == 0 && ai + 1 < argc) {
            /* born with its sinks off (thermal policy): see g_sink_paused */
            int paused = atoi(argv[++ai]) & 3;
            for (int i = 0; i < MAX_CAMERAS; i++)
                g_sink_paused[i] = (paused >> i) & 1;
        } else if (a[0] == '-' && a[1] != '\0' && a[2] != '\0' && ai + 1 < argc) {
            char type = a[1];                 /* c, W, H, f, b */
            int idx = a[2] - '0';             /* camera index 0/1 */
            if (idx < 0 || idx >= MAX_CAMERAS) {
                print_usage(argv[0]);
                return 1;
            }
            int val = atoi(argv[++ai]);
            switch (type) {
            case 'c': g_cam[idx].vi_dev = val; break;
            case 'W': g_cam[idx].width = val; break;
            case 'H': g_cam[idx].height = val; break;
            case 'f': g_cam[idx].fps = val; break;
            case 'b': g_cam[idx].bitrate = val; break;
            case 'r': g_cam[idx].rotate = val; break;
            case 'e': g_cam[idx].ev_bias = val; break;
            case 'B': g_cam[idx].brightness = val; break;
            case 'S': g_cam[idx].saturation = val; break;
            case 'D': g_cam[idx].nr2d = val; break;
            case 'T': g_cam[idx].nr3d = val; break;
            case 'C': g_cam[idx].contrast = val; break;
            case 'P': g_cam[idx].sharpness = val; break;
            case 'u': g_cam[idx].use_cur_win = val; break;
            case 'o': if (val >= 0) cam_ve_online[idx] = val ? 1 : 0; break;
            default:
                print_usage(argv[0]);
                return 1;
            }
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (photo_cam >= 0 && photo_out) {
        int idx = photo_cam < MAX_CAMERAS ? photo_cam : 0;
        int n = snapshot_single_shot(g_cam[idx].vi_dev, g_cam[idx].width,
                                     g_cam[idx].height, photo_quality,
                                     photo_out, photo_thumb_out);
        if (n > 0) {
            printf("PHOTO %s %d\n", photo_out, n);
            fflush(stdout);
            _exit(0);
        }
        fprintf(stderr, "PHOTO ERR cam%d\n", idx);
        _exit(1);
    }

    if (num_cameras < 1) num_cameras = 1;
    if (num_cameras > MAX_CAMERAS) num_cameras = MAX_CAMERAS;
    if (single_cam < 0 || single_cam >= MAX_CAMERAS)
        single_cam = (single_cam >= 0 && single_cam >= MAX_CAMERAS) ? 0 : single_cam;

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    install_crash_reporter();

    printf("=== reGlasses RTSP Streamer (Dual Cam) ===\n");
    if (single_cam >= 0)
        printf("  Single camera: %d, RTSP: %s:%d\n", single_cam, bind_ip, port);
    else
        printf("  Cameras: %d, RTSP: %s:%d\n", num_cameras, bind_ip, port);

    /* --- Initialize MPP system --- */
    int ret;
    MPP_SYS_CONF_S sys_conf;
    memset(&sys_conf, 0, sizeof(sys_conf));
    sys_conf.nAlignWidth = 32;
    ret = AW_MPI_SYS_SetConf(&sys_conf);
    if (ret != SUCCESS) {
        fprintf(stderr, "ERROR: AW_MPI_SYS_SetConf failed: %d\n", ret);
        return 1;
    }

    ret = AW_MPI_SYS_Init();
    if (ret != SUCCESS) {
        fprintf(stderr, "ERROR: AW_MPI_SYS_Init failed: %d\n", ret);
        return 1;
    }

    /* --- Create RTSP server --- */
    /* Kill the 5s ourIPAddress() multicast-loopback probe (fails on the
     * NCM point-to-point link). ONLY pin when the user gave a real IP;
     * with 0.0.0.0 let live555 auto-detect (works on any interface,
     * just ~5s slower on first DESCRIBE). Pinning to a hardcoded IP
     * breaks the server when that interface doesn't exist yet. */
    {
        extern unsigned int ReceivingInterfaceAddr; /* GroupsockHelper.cpp,
                                                     * C++ linkage like us */
        if (strcmp(bind_ip, "0.0.0.0") != 0) {
            ReceivingInterfaceAddr = inet_addr(bind_ip);
            fprintf(stderr, "rtp interface address pinned: %s\n", bind_ip);
        }
    }
    g_server = TinyServer::createServer(bind_ip, port);
    if (!g_server) {
        fprintf(stderr, "ERROR: Failed to create RTSP server\n");
        AW_MPI_SYS_Exit();
        return 1;
    }
    if (auth_pass[0]) {
        UserAuthenticationDatabase *authDb =
            new UserAuthenticationDatabase("reGoggles");
        authDb->addUserRecord("user", auth_pass);
        g_server->getRTSPServer()->setAuthenticationDatabase(authDb);
        printf("  RTSP auth: user / %s\n", auth_pass);
    }
    g_server->runWithNewThread();
    for (int i = 0; i < MAX_CAMERAS; i++) {
        if (webrtc_port[i] > 0) {
            webrtc_start(i, webrtc_port[i], i == 0 ? webrtc_force_idr_0 : webrtc_force_idr_1);
            printf("  WebRTC cam%d: :%d\n", i, webrtc_port[i]);
        }
    }
    if (webrtc_port[0] > 0 || webrtc_port[1] > 0)
        webrtc_tap_init();
    /* The audio capture starts before the pipelines exist: its ALSA open
     * takes ~300 ms and the encoder holds the first frames for seconds, so
     * a capture started after the build begins AFTER the first video frame
     * (bench 11-26: audio 0.65 s late). */
    if (record_dir && (record_audio || record_wav)) {
        if (record_mics || record_gain != INT_MIN)
            rec_audio_configure(record_mics, record_gain);
        rec_audio_prearm(record_dir);
    }
    /* The AAC encoders too: creating one stalls the board for ~0.5 s and
     * must not land on a pipeline that is starting to stream */
    if (record_dir && record_audio) {
        int n = 0;
        for (int i = 0; i < MAX_CAMERAS; i++)
            n += (g_cam[i].active && (record_mask & (1 << i))) ? 1 : 0;
        rec_audio_encoders(n);
    }
    /* --- Initialize cameras (phase 1: build ALL pipelines + binds) --- */
    int active_count = 0;
    if (single_cam >= 0) {
        if (init_camera(&g_cam[single_cam], single_cam, port, bind_ip) == 0) {
            active_count++;
        }
    } else {
        /* the fwd-bus sensor (cam2 behind PY32) fails its detect ~15%
         * of bring-ups (i2c-3 NACK burst) and the failed pipeline
         * teardown stuns the OTHER sensor via the shared tdm — a
         * per-camera retry is not enough, restart every camera */
        for (int round = 0; round < 3 && active_count < num_cameras; round++) {
            if (round > 0) {
                fprintf(stderr, "init incomplete (%d/%d), restarting all cameras\n",
                        active_count, num_cameras);
                usleep(500 * 1000);
            }
            active_count = 0;
            for (int i = 0; i < num_cameras; i++) {
                if (g_cam[i].active)
                    deinit_camera(&g_cam[i], i);
                if (init_camera(&g_cam[i], i, port, bind_ip) == 0) {
                    active_count++;
                }
            }
        }
    }

    if (active_count == 0) {
        fprintf(stderr, "ERROR: No cameras initialized, exiting\n");
        g_server->stop();
        AW_MPI_SYS_Exit();
        return 1;
    }

    /* --- Phase 2: start streaming on every built camera (multi_CDR order) --- */
    if (single_cam >= 0) {
        if (g_cam[single_cam].active)
            start_camera(&g_cam[single_cam], single_cam);
    } else {
        for (int i = 0; i < num_cameras; i++) {
            if (g_cam[i].active)
                start_camera(&g_cam[i], i);
        }
    }

    if (snapshot_enable)
        printf("  Snapshot: on-demand secondary VIPP (cam0->vipp%d, cam1->vipp%d)\n",
               snap_vipps[0], snap_vipps[1]);
    /* record sink: opened AFTER the pipelines are built so SPS/PPS are
     * known; files start on the next IDR. */
    if (record_dir && active_count > 0) {
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (!g_cam[i].active || !(record_mask & (1 << i)))
                continue;
            g_rec[i] = recorder_open(i, record_dir, g_cam[i].width,
                                     g_cam[i].height, g_cam[i].fps, i,
                                     record_seg_s, record_audio);
            if (g_rec[i]) {
                recorder_set_headers(g_rec[i], &g_cam[i].sps_pps);
                printf("  Record cam%d: %s (seg %ds)\n", i, record_dir, record_seg_s);
            } else
                fprintf(stderr, "WARN: recorder_open cam%d failed, not recording\n", i);
        }
        if (record_wav)
            g_wav = rec_audio_wav_open(record_dir) == 0;
        if (!g_rec[0] && !g_rec[1])
            fprintf(stderr, "WARN: no recorder could be opened — recording disabled\n");
        else
            AW_MPI_VENC_RequestIDR(0, 1);
    }
    printf("=== Streaming %d camera(s) (Ctrl+C to stop) ===\n", active_count);
    {
        pthread_t tid;
        pthread_create(&tid, NULL, isp_ctrl_thread, NULL);
        pthread_create(&tid, NULL, rec_ctrl_thread, NULL);
    if (snapshot_enable) pthread_create(&tid, NULL, snap_req_thread, NULL);
    }

    /* Capture loop: every active camera is polled in turn (the one-buffer
     * online encoder needs each stream released within one frame interval).
     * No periodic forced IDR: a RequestIDR stalls the vendor encoder for
     * ~0.5 s (= 15 dropped frames); the 1 s GOP with in-band SPS/PPS syncs
     * new viewers, and WebRTC PLI asks for one on demand. */
    time_t stream_t0 = time(NULL);
    time_t stats_t = time(NULL);
    time_t frames_t = 0;
    char frames_path[80];
    unsigned long stats_frames[MAX_CAMERAS] = {0};
    unsigned long stats_bytes[MAX_CAMERAS] = {0};

    /* Encoded-frame counters, rewritten once a second: camerad reads the
     * file, so a client can tell "process up" from "pictures flowing" */
    snprintf(frames_path, sizeof(frames_path), "/tmp/rg_media_frames.%d",
             (int)getpid());
    /* Bring-up watchdog in its own thread: the loop below can itself hang
     * inside libmpi (a GetStream that never returns on a wedged VI), so a
     * check in the loop would never run in exactly the case it is for. */
    static struct { time_t t0; } bw = { stream_t0 };
    pthread_t bw_tid;
    if (pthread_create(&bw_tid, NULL, bringup_watchdog, &bw) == 0)
        pthread_detach(bw_tid);
    while (g_running) {
        time_t now = time(NULL);
        if (now != frames_t) {
            char tmp[96];
            snprintf(tmp, sizeof(tmp), "%s.tmp", frames_path);
            FILE *ff = fopen(tmp, "w");
            if (ff) {
                fprintf(ff, "%lu %lu\n", cam_frames[0], cam_frames[1]);
                fclose(ff);
                rename(tmp, frames_path);
            }
            frames_t = now;
        }
        if (now - stats_t >= 10) {
            for (int i = 0; i < MAX_CAMERAS; i++) {
                if (!g_cam[i].active)
                    continue;
                unsigned long df = cam_frames[i] - stats_frames[i];
                unsigned long db = cam_bytes[i] - stats_bytes[i];
                printf("venc cam%d: %lu frames/10s = %.1f fps, %lu kB/s\n",
                       i, df, df / 10.0, db / 10240);
                stats_frames[i] = cam_frames[i];
                stats_bytes[i] = cam_bytes[i];
            }
            stats_t = now;
        }
        rec_ctrl_service();
        for (int i = 0; i < MAX_CAMERAS; i++)
            if (g_cam[i].active)
                camera_stream_one(i);
        usleep(5000);
    }

    /* --- Cleanup --- */
    printf("\n=== Stopping ===\n");
    unlink(frames_path);
    /* the teardown can crash after everything is sealed; a core per exit
     * is worth less than the flash it fills — RG_CORE=1 keeps them */
    {
        struct rlimit r;
        if (getenv("RG_CORE")) {
            getrlimit(RLIMIT_CORE, &r);
            r.rlim_cur = r.rlim_max;
        } else {
            r.rlim_cur = 0;
            r.rlim_max = 0;
        }
        setrlimit(RLIMIT_CORE, &r);
    }
    /* seal recordings BEFORE the encoders go down: StopChn flushes the
     * muxer while VENC still holds the last SPS/PPS */
    for (int i = 0; i < MAX_CAMERAS; i++) {
        if (g_rec[i]) {
            long long total = recorder_close(g_rec[i]);
            printf("  Record cam%d closed: %lld B\n", i, total);
            g_rec[i] = NULL;
        }
    }
    if (g_wav) {
        g_wav = 0;
        rec_audio_wav_close();
    }
    deinit_all_cameras();
    printf("  cameras down\n");
    AW_MPI_SYS_Exit();
    printf("  mpp down\n");
    g_server->stop();
    printf("  rtsp down\n");
    printf("=== Stopped ===\n");

    return 0;
}
