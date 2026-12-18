#ifndef RG_SNAPSHOT_H
#define RG_SNAPSHOT_H
#ifdef __cplusplus
extern "C" {
#endif

/* On-demand secondary-VIPP offline JPEG capture (live photo + segment
 * thumbnails while primary H264 VIPP keeps running) plus standalone
 * single-shot full-res photo capture when idle. */

/* Open secondary offline VIPP (vipp8 for cam0, vipp9 for cam1) on demand at
 * dst_w x dst_h NV12 (use_current_win=1), grab one frame via GetFrame, encode
 * via PT_JPEG VENC (SendFrame), write atomically to `path`, then close both
 * VIPP and VENC immediately so idle overhead is zero. Returns bytes or <0. */
int snapshot_grab_live(int cam, int snap_vipp, int dst_w, int dst_h,
                       int quality, int jpeg_chn, const char *path);

/* Standalone single-shot JPEG capture when the camera is idle: opens vi_dev
 * (0 or 1) offline at w x h (LBC), lets AE settle, writes one JPEG atomically
 * to `path` (and optional scaled thumbnail to `thumb_path` via snap_vipp if
 * non-NULL). Returns main JPEG bytes written, <0 on error. */
int snapshot_single_shot(int vi_dev, int w, int h, int quality,
                         const char *path, const char *thumb_path);

#ifdef __cplusplus
}
#endif
#endif
