/* Minimal JPEG encode probe: VI(dev) → VirChn0 → JPEG VENC, offline,
 * single frame to /mnt/UDISK/jpegtest.jpg. Build with the media-pipeline
 * Makefile's flags. Usage: jpeg_probe <vi_dev> <w> <h> [online=0] */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#include <include/media/mm_comm_vi.h>
#include <include/media/mm_comm_venc.h>
#include <include/media/mm_comm_sys.h>
#include <include/media/mpi_sys.h>
#include <include/media/mpi_vi.h>
#include <include/media/mpi_isp.h>
#include <include/media/mpi_venc.h>
#include <include/media/mpi_videoformat_conversion.h>

#define LOG(fmt, ...) fprintf(stderr, "probe: " fmt "\n", ##__VA_ARGS__)
#define CHK(x) do { ERRORTYPE _r = (x); if (_r != SUCCESS) { LOG("%s ret=0x%x", #x, _r); return 1; } } while (0)

int main(int argc, char **argv)
{
    int dev = argc > 1 ? atoi(argv[1]) : 0;
    int w = argc > 2 ? atoi(argv[2]) : 2000;
    int h = argc > 3 ? atoi(argv[3]) : 1488;
    int online = argc > 4 ? atoi(argv[4]) : 0;
    /* the VE JPEG encoder cannot scale LBC input (CedarvVideoEncInit:
     * "ScalerReduce and LBC Pix can not be used at the same time") —
     * output must match the source size */
    int jw = w, jh = h;
    LOG("dev=%d %dx%d → jpeg %dx%d online=%d", dev, w, h, jw, jh, online);
    MPP_SYS_CONF_S sc; memset(&sc, 0, sizeof(sc)); sc.nAlignWidth = 32;
    CHK(AW_MPI_SYS_SetConf(&sc));
    CHK(AW_MPI_SYS_Init());
    VI_ATTR_S vi;
    memset(&vi, 0, sizeof(vi));
    vi.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    vi.memtype = V4L2_MEMORY_MMAP;
    vi.format.pixelformat = map_PIXEL_FORMAT_E_to_V4L2_PIX_FMT(MM_PIXEL_FORMAT_YUV_AW_LBC_2_5X);
    vi.format.field = V4L2_FIELD_NONE;
    vi.format.colorspace = V4L2_COLORSPACE_REC709;
    vi.format.width = w; vi.format.height = h;
    vi.fps = 30;
    vi.use_current_win = 0;
    vi.wdr_mode = 0;
    vi.nbufs = online ? 2 : 3;
    vi.nplanes = 2;
    vi.drop_frame_num = 0;
    vi.mOnlineEnable = online;
    vi.mOnlineShareBufNum = 1;
    CHK(AW_MPI_VI_CreateVipp(dev));
    CHK(AW_MPI_VI_SetVippAttr(dev, &vi));
    AW_MPI_ISP_Init_AE_SetExposureBias(dev, 4);
    CHK(AW_MPI_ISP_Init(dev));
    CHK(AW_MPI_VI_CreateVirChn(dev, 0, NULL));
    CHK(AW_MPI_VI_EnableVipp(dev));
    CHK(AW_MPI_ISP_Run(dev));
    usleep(300 * 1000);   /* let AE settle a little */
    VENC_CHN_ATTR_S a;
    memset(&a, 0, sizeof(a));
    a.VeAttr.Type = PT_JPEG;
    a.VeAttr.mVippID = dev;
    a.VeAttr.mOnlineEnable = online;
    a.VeAttr.mOnlineShareBufNum = 1;
    a.VeAttr.AttrJpeg.bOnlineEnableInsertPicture = online ? TRUE : FALSE;
    a.VeAttr.AttrJpeg.BufSize = jw * jh;
    a.VeAttr.AttrJpeg.mThreshSize = jw * jh / 2;
    a.VeAttr.AttrJpeg.bByFrame = TRUE;
    a.VeAttr.AttrJpeg.PicWidth = jw;
    a.VeAttr.AttrJpeg.PicHeight = jh;
    a.VeAttr.MaxKeyInterval = 1;
    a.VeAttr.SrcPicWidth = w; a.VeAttr.SrcPicHeight = h;
    a.VeAttr.Field = VIDEO_FIELD_FRAME;
    a.VeAttr.PixelFormat = MM_PIXEL_FORMAT_YUV_AW_LBC_2_5X;
    a.VeAttr.OutputFormat = VENC_OUTPUT_SAME_AS_INPUT;
    a.VeAttr.stColorSpaceInfo.eColorSpace = CS_BT709_FULL;
    CHK(AW_MPI_VENC_CreateChn(0, &a));
    VENC_PARAM_JPEG_S jp; memset(&jp, 0, sizeof(jp)); jp.Qfactor = 80;
    AW_MPI_VENC_SetJpegParam(0, &jp);
    MPP_CHN_S vic = {MOD_ID_VIU, dev, 0}, vec = {MOD_ID_VENC, 0, 0};
    CHK(AW_MPI_SYS_Bind(&vic, &vec));
    CHK(AW_MPI_VI_EnableVirChn(dev, 0));
    ERRORTYPE r = AW_MPI_VENC_StartRecvPic(0);
    LOG("StartRecvPic ret=0x%x", r);
    if (r != SUCCESS) return 2;
    VENC_PACK_S pack; VENC_STREAM_S st;
    memset(&pack, 0, sizeof(pack)); memset(&st, 0, sizeof(st));
    st.mPackCount = 1; st.mpPack = &pack;
    r = AW_MPI_VENC_GetStream(0, &st, 3000);
    LOG("GetStream ret=0x%x", r);
    if (r == SUCCESS) {
        int fd = open("/mnt/UDISK/jpegtest.jpg", O_RDWR | O_CREAT | O_TRUNC, 0644);
        long long t = 0;
        if (pack.mpAddr0 && pack.mLen0) t += write(fd, pack.mpAddr0, pack.mLen0);
        if (pack.mpAddr1 && pack.mLen1) t += write(fd, pack.mpAddr1, pack.mLen1);
        if (pack.mpAddr2 && pack.mLen2) t += write(fd, pack.mpAddr2, pack.mLen2);
        close(fd);
        LOG("wrote %lld B", t);
    }
    AW_MPI_VENC_ReleaseStream(0, &st);
    AW_MPI_VENC_StopRecvPic(0);
    AW_MPI_SYS_UnBind(&vic, &vec);
    AW_MPI_VENC_DestroyChn(0);
    AW_MPI_VI_DisableVirChn(dev, 0);
    AW_MPI_VI_DestroyVirChn(dev, 0);
    AW_MPI_ISP_Stop(dev);
    AW_MPI_VI_DisableVipp(dev);
    AW_MPI_VI_DestroyVipp(dev);
    AW_MPI_SYS_Exit();
    return r == SUCCESS ? 0 : 3;
}
