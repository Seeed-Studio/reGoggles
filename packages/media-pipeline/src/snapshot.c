/* JPEG snapshot channel (offline secondary VIPP + PT_JPEG VENC) and standalone
 * single-shot photo capture. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/resource.h>

#include <include/media/mm_comm_vi.h>
#include <include/media/mm_comm_venc.h>
#include <include/media/mm_comm_sys.h>
#include <include/media/mpi_vi.h>
#include <include/media/mpi_isp.h>
#include <include/media/mpi_venc.h>
#include <include/media/mpi_sys.h>
#include <include/media/mm_common.h>
#include <include/media/mpi_videoformat_conversion.h>

#ifndef V4L2_MODE_IMAGE
#define V4L2_MODE_IMAGE 0x0003
#endif

#include "snapshot.h"

#define ALOGD(fmt, ...) fprintf(stderr, "snap: " fmt "\n", ##__VA_ARGS__)
#define ALOGE(fmt, ...) fprintf(stderr, "snap ERR: " fmt "\n", ##__VA_ARGS__)

static long long write_jpeg_atomic(const char *path, const VENC_PACK_S *pack)
{
    char tmp[280];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        ALOGE("open %s: %s", tmp, strerror(errno));
        return -1;
    }
    const unsigned char *addr[3] = { pack->mpAddr0, pack->mpAddr1, pack->mpAddr2 };
    const unsigned int len[3] = { pack->mLen0, pack->mLen1, pack->mLen2 };
    long long total = 0;
    for (int i = 0; i < 3; i++) {
        if (addr[i] && len[i]) {
            ssize_t w = write(fd, addr[i], len[i]);
            if (w != (ssize_t)len[i]) {
                close(fd);
                unlink(tmp);
                return -1;
            }
            total += w;
        }
    }
    fsync(fd);
    close(fd);
    if (total <= 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return total;
}

static long long snap_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#define STAGE(i) st[i] = snap_mono_ms()   /* the grab's stage stamps, see snapshot_grab_live */

int snapshot_grab_live(int cam, int snap_vipp, int dst_w, int dst_h,
                       int quality, int jpeg_chn, const char *path)
{
    /* stage stamps: start, CreateVipp, SetVippAttr, CreateVirChn, EnableVipp,
     * EnableVirChn, GetFrame, encoder ready, JPEG written, torn down */
    long long st[10];
    struct rusage ru0, ru1;
    st[0] = snap_mono_ms();
    getrusage(RUSAGE_SELF, &ru0);
    long long t0 = st[0];
    char vpath[24];
    snprintf(vpath, sizeof(vpath), "/dev/video%d", snap_vipp);
    if (access(vpath, F_OK) != 0) {
        ALOGE("cam%d %s missing", cam, vpath);
        return -1;
    }
    if (quality < 10 || quality > 99)
        quality = 85;
    dst_w &= ~1;
    dst_h &= ~1;
    if (dst_w < 64 || dst_h < 64)
        return -1;

    ERRORTYPE ret = AW_MPI_VI_CreateVipp(snap_vipp);
    if (ret != SUCCESS) {
        ALOGE("cam%d CreateVipp(%d) ret=0x%x", cam, snap_vipp, ret);
        return -1;
    }
    STAGE(1);

    VI_ATTR_S vi;
    memset(&vi, 0, sizeof(vi));
    vi.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    vi.memtype = V4L2_MEMORY_MMAP;
    vi.format.pixelformat = map_PIXEL_FORMAT_E_to_V4L2_PIX_FMT(MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420);
    vi.format.field = V4L2_FIELD_NONE;
    vi.format.colorspace = V4L2_COLORSPACE_REC709;
    vi.format.width = dst_w;
    vi.format.height = dst_h;
    vi.fps = 30;
    vi.capturemode = V4L2_MODE_IMAGE;   /* single still: the driver allocates ONE buffer */
    vi.use_current_win = 1;    /* share active sensor window; hardware VIPP scales */
    vi.wdr_mode = 0;
    vi.nbufs = 1;
    vi.nplanes = 2;
    vi.drop_frame_num = 2;     /* skip frames before VIPP load_para latches chroma_ds (YUV422->420) */
    vi.mOnlineEnable = 0;
    vi.mOnlineShareBufNum = 0;

    ret = AW_MPI_VI_SetVippAttr(snap_vipp, &vi);
    if (ret != SUCCESS) {
        ALOGE("cam%d SetVippAttr(%d %dx%d) ret=0x%x", cam, snap_vipp, dst_w, dst_h, ret);
        AW_MPI_VI_DestroyVipp(snap_vipp);
        return -1;
    }
    STAGE(2);

    ViVirChnAttrS vattr;
    memset(&vattr, 0, sizeof(vattr));
    vattr.mbRecvInIdleState = FALSE;
    vattr.mCacheFrameNum = 1;
    vattr.mCachePolicy = 0;
    ret = AW_MPI_VI_CreateVirChn(snap_vipp, 0, &vattr);
    if (ret != SUCCESS) {
        ALOGE("cam%d CreateVirChn(%d,0) ret=0x%x", cam, snap_vipp, ret);
        AW_MPI_VI_DestroyVipp(snap_vipp);
        return -1;
    }
    STAGE(3);
    ret = AW_MPI_VI_EnableVipp(snap_vipp);
    if (ret != SUCCESS) {
        ALOGE("cam%d EnableVipp(%d) ret=0x%x after %lldms", cam, snap_vipp, ret, snap_mono_ms() - st[3]);
        AW_MPI_VI_DestroyVirChn(snap_vipp, 0);
        AW_MPI_VI_DestroyVipp(snap_vipp);
        return -1;
    }
    STAGE(4);
    ret = AW_MPI_VI_EnableVirChn(snap_vipp, 0);
    if (ret != SUCCESS) {
        ALOGE("cam%d EnableVirChn(%d,0) ret=0x%x after %lldms", cam, snap_vipp, ret, snap_mono_ms() - st[4]);
        AW_MPI_VI_DestroyVirChn(snap_vipp, 0);
        AW_MPI_VI_DisableVipp(snap_vipp);
        AW_MPI_VI_DestroyVipp(snap_vipp);
        return -1;
    }
    STAGE(5);

    VIDEO_FRAME_INFO_S frame;
    memset(&frame, 0, sizeof(frame));
    ret = AW_MPI_VI_GetFrame(snap_vipp, 0, &frame, 2500);
    if (ret != SUCCESS) {
        ALOGE("cam%d VI_GetFrame(vipp%d) ret=0x%x after %lldms", cam, snap_vipp, ret,
              snap_mono_ms() - st[5]);
        AW_MPI_VI_DisableVirChn(snap_vipp, 0);
        AW_MPI_VI_DestroyVirChn(snap_vipp, 0);
        AW_MPI_VI_DisableVipp(snap_vipp);
        AW_MPI_VI_DestroyVipp(snap_vipp);
        return -1;
    }
    STAGE(6);

    unsigned dst = (unsigned)dst_w * (unsigned)dst_h;
    unsigned vbv = ((dst * 3 / 4) + 1023u) & ~1023u;
    if (vbv < 512 * 1024)
        vbv = 512 * 1024;
    if (vbv > 2304 * 1024)
        vbv = 2304 * 1024;

    VENC_CHN_ATTR_S attr;
    memset(&attr, 0, sizeof(attr));
    attr.VeAttr.Type = PT_JPEG;
    attr.VeAttr.mVippID = snap_vipp;
    attr.VeAttr.mOnlineEnable = 0;
    attr.VeAttr.mOnlineShareBufNum = 0;
    attr.VeAttr.AttrJpeg.bOnlineEnableInsertPicture = FALSE;
    attr.VeAttr.AttrJpeg.BufSize = vbv;
    attr.VeAttr.AttrJpeg.mThreshSize = vbv / 2;
    attr.VeAttr.AttrJpeg.bByFrame = TRUE;
    attr.VeAttr.AttrJpeg.PicWidth = dst_w;
    attr.VeAttr.AttrJpeg.PicHeight = dst_h;
    attr.VeAttr.AttrJpeg.bSupportDCF = FALSE;
    attr.VeAttr.MaxKeyInterval = 1;
    attr.VeAttr.SrcPicWidth = dst_w;
    attr.VeAttr.SrcPicHeight = dst_h;
    attr.VeAttr.Field = VIDEO_FIELD_FRAME;
    attr.VeAttr.PixelFormat = MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    attr.VeAttr.OutputFormat = VENC_OUTPUT_SAME_AS_INPUT;
    attr.VeAttr.stColorSpaceInfo.eColorSpace = CS_BT709_FULL;

    long long total = -1;
    ret = AW_MPI_VENC_CreateChn(jpeg_chn, &attr);
    if (ret == SUCCESS) {
        VENC_PARAM_JPEG_S jp;
        memset(&jp, 0, sizeof(jp));
        jp.Qfactor = quality;
        AW_MPI_VENC_SetJpegParam(jpeg_chn, &jp);
        AW_MPI_VENC_ForbidDiscardingFrame(jpeg_chn, TRUE);
        if (AW_MPI_VENC_StartRecvPic(jpeg_chn) == SUCCESS) {
            STAGE(7);
            if (AW_MPI_VENC_SendFrame(jpeg_chn, &frame, 0) == SUCCESS) {
                VENC_PACK_S pack;
                VENC_STREAM_S stream;
                memset(&pack, 0, sizeof(pack));
                memset(&stream, 0, sizeof(stream));
                stream.mPackCount = 1;
                stream.mpPack = &pack;
                ERRORTYPE gret = AW_MPI_VENC_GetStream(jpeg_chn, &stream, 2500);
                if (gret == SUCCESS) {
                    total = write_jpeg_atomic(path, &pack);
                    STAGE(8);
                    AW_MPI_VENC_ReleaseStream(jpeg_chn, &stream);
                } else {
                    ALOGE("cam%d VENC_GetStream(%d) ret=0x%x after %lldms",
                          cam, jpeg_chn, gret, snap_mono_ms() - t0);
                }
            } else {
                ALOGE("cam%d VENC_SendFrame(%d) failed", cam, jpeg_chn);
            }
            AW_MPI_VENC_StopRecvPic(jpeg_chn);
        }
        AW_MPI_VENC_DestroyChn(jpeg_chn);
    } else {
        ALOGE("cam%d VENC_CreateChn(%d) ret=0x%x", cam, jpeg_chn, ret);
    }

    AW_MPI_VI_ReleaseFrame(snap_vipp, 0, &frame);
    AW_MPI_VI_DisableVirChn(snap_vipp, 0);
    AW_MPI_VI_DestroyVirChn(snap_vipp, 0);
    AW_MPI_VI_DisableVipp(snap_vipp);
    AW_MPI_VI_DestroyVipp(snap_vipp);
    STAGE(9);

    if (total > 0)
        ALOGD("cam%d live snap vipp%d %dx%d q%d -> %s (%lld B, %lld ms: vi %lld, frame %lld, enc %lld, jpeg %lld; steps vipp %lld attr %lld vir %lld en %lld env %lld frame %lld chn %lld jpg %lld teardown %lld)",
              cam, snap_vipp, dst_w, dst_h, quality, path, total, st[9] - t0,
              st[5] - t0, st[6] - st[5], st[7] - st[6], st[9] - st[7],
              st[1] - st[0], st[2] - st[1], st[3] - st[2], st[4] - st[3], st[5] - st[4],
              st[6] - st[5], st[7] - st[6], st[8] - st[7], st[9] - st[8]);
    getrusage(RUSAGE_SELF, &ru1);
    ALOGD("grab page faults: %ld major, %ld minor", ru1.ru_majflt - ru0.ru_majflt,
          ru1.ru_minflt - ru0.ru_minflt);
    return (int)total;
}

int snapshot_single_shot(int vi_dev, int w, int h, int quality,
                         const char *path, const char *thumb_path)
{
    (void)thumb_path;
    if (quality < 10 || quality > 99)
        quality = 85;
    MPP_SYS_CONF_S sc;
    memset(&sc, 0, sizeof(sc));
    sc.nAlignWidth = 32;
    if (AW_MPI_SYS_SetConf(&sc) != SUCCESS || AW_MPI_SYS_Init() != SUCCESS)
        return -1;

    VI_ATTR_S vi;
    memset(&vi, 0, sizeof(vi));
    vi.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    vi.memtype = V4L2_MEMORY_MMAP;
    vi.format.pixelformat = map_PIXEL_FORMAT_E_to_V4L2_PIX_FMT(MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420);
    vi.format.field = V4L2_FIELD_NONE;
    vi.format.colorspace = V4L2_COLORSPACE_REC709;
    vi.format.width = w;
    vi.format.height = h;
    vi.fps = 30;
    vi.use_current_win = 0;
    vi.wdr_mode = 0;
    vi.nbufs = 3;
    vi.nplanes = 2;
    vi.drop_frame_num = 0;
    vi.mOnlineEnable = 0;
    vi.mOnlineShareBufNum = 0;

    if (AW_MPI_VI_CreateVipp(vi_dev) != SUCCESS ||
        AW_MPI_VI_SetVippAttr(vi_dev, &vi) != SUCCESS) {
        AW_MPI_VI_DestroyVipp(vi_dev);
        AW_MPI_SYS_Exit();
        return -1;
    }
    AW_MPI_ISP_Init_AE_SetExposureBias(vi_dev, 4);
    AW_MPI_ISP_Init_SetFlicker(vi_dev, 1);
    AW_MPI_ISP_Init(vi_dev);
    if (AW_MPI_VI_CreateVirChn(vi_dev, 0, NULL) != SUCCESS ||
        AW_MPI_VI_EnableVipp(vi_dev) != SUCCESS) {
        AW_MPI_ISP_Stop(vi_dev);
        AW_MPI_VI_DestroyVirChn(vi_dev, 0);
        AW_MPI_VI_DestroyVipp(vi_dev);
        AW_MPI_SYS_Exit();
        return -1;
    }
    AW_MPI_ISP_Run(vi_dev);
    if (AW_MPI_VI_EnableVirChn(vi_dev, 0) != SUCCESS) {
        AW_MPI_ISP_Stop(vi_dev);
        AW_MPI_VI_DestroyVirChn(vi_dev, 0);
        AW_MPI_VI_DisableVipp(vi_dev);
        AW_MPI_VI_DestroyVipp(vi_dev);
        AW_MPI_SYS_Exit();
        return -1;
    }

    VIDEO_FRAME_INFO_S frame;
    int got_frame = 0;
    for (int f = 0; f < 45; f++) {
        memset(&frame, 0, sizeof(frame));
        if (AW_MPI_VI_GetFrame(vi_dev, 0, &frame, 2000) != SUCCESS)
            break;
        if (f < 44) {
            AW_MPI_VI_ReleaseFrame(vi_dev, 0, &frame);
        } else {
            got_frame = 1;
        }
    }

    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof(a));
    a.VeAttr.Type = PT_JPEG;
    a.VeAttr.mVippID = vi_dev;
    a.VeAttr.mOnlineEnable = 0;
    a.VeAttr.mOnlineShareBufNum = 0;
    a.VeAttr.AttrJpeg.bOnlineEnableInsertPicture = FALSE;
    a.VeAttr.AttrJpeg.BufSize = (unsigned)w * (unsigned)h;
    a.VeAttr.AttrJpeg.mThreshSize = (unsigned)w * (unsigned)h / 2;
    a.VeAttr.AttrJpeg.bByFrame = TRUE;
    a.VeAttr.AttrJpeg.PicWidth = w;
    a.VeAttr.AttrJpeg.PicHeight = h;
    a.VeAttr.MaxKeyInterval = 1;
    a.VeAttr.SrcPicWidth = w;
    a.VeAttr.SrcPicHeight = h;
    a.VeAttr.Field = VIDEO_FIELD_FRAME;
    a.VeAttr.PixelFormat = MM_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    a.VeAttr.OutputFormat = VENC_OUTPUT_SAME_AS_INPUT;
    a.VeAttr.stColorSpaceInfo.eColorSpace = CS_BT709_FULL;

    long long total = -1;
    if (got_frame && AW_MPI_VENC_CreateChn(0, &a) == SUCCESS) {
        VENC_PARAM_JPEG_S jp;
        memset(&jp, 0, sizeof(jp));
        jp.Qfactor = quality;
        AW_MPI_VENC_SetJpegParam(0, &jp);
        AW_MPI_VENC_ForbidDiscardingFrame(0, TRUE);
        if (AW_MPI_VENC_StartRecvPic(0) == SUCCESS) {
            if (AW_MPI_VENC_SendFrame(0, &frame, 0) == SUCCESS) {
                VENC_PACK_S pack;
                VENC_STREAM_S st;
                memset(&pack, 0, sizeof(pack));
                memset(&st, 0, sizeof(st));
                st.mPackCount = 1;
                st.mpPack = &pack;
                if (AW_MPI_VENC_GetStream(0, &st, 3000) == SUCCESS) {
                    total = write_jpeg_atomic(path, &pack);
                    AW_MPI_VENC_ReleaseStream(0, &st);
                    /* the encoder teardown races its worker thread and can
                     * segfault; the photo is on disk, exit releases the rest */
                    return (int)total;
                }
            }
            AW_MPI_VENC_StopRecvPic(0);
        }
        AW_MPI_VENC_DestroyChn(0);
    }
    if (got_frame)
        AW_MPI_VI_ReleaseFrame(vi_dev, 0, &frame);
    AW_MPI_VI_DisableVirChn(vi_dev, 0);
    AW_MPI_VI_DestroyVirChn(vi_dev, 0);
    AW_MPI_VI_DisableVipp(vi_dev);
    AW_MPI_VI_DestroyVipp(vi_dev);
    return (int)total;
}
