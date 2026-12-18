# Internal Makefile for media-pipeline
# Follows demo_uvc's LOCAL_ variable pattern so command-line CXXFLAGS/LDFLAGS
# from OpenWrt are captured and extended (not silently overridden).

STAGING_DIR ?= $(error STAGING_DIR not set)
PLAT_RTSP ?= $(error PLAT_RTSP is required)
LINUX_USER_HEADERS ?= $(error LINUX_USER_HEADERS not set)
CC ?= cc

# WebRTC sink: libpeer vendored+patched in the webrtcd package; its
# static libs are built by that package's build into its build_dir
LIBPEER_DIR ?= ../../webrtcd/libpeer
LIBPEER_BUILD ?= $(error LIBPEER_BUILD is required)
# explicit paths (the webrtcd link shape): -l search order proved flaky
LIBPEER_LIBS := $(LIBPEER_BUILD)/src/libpeer.a $(wildcard $(LIBPEER_BUILD)/dist/lib/*.a)


EYESEE_MPP_INCLUDE := $(STAGING_DIR)/usr/include/eyesee-mpp
EYESEE_MPP_LIBDIR := $(STAGING_DIR)/usr/lib/eyesee-mpp

INCLUDE_DIRS := \
    $(EYESEE_MPP_INCLUDE)/middleware/include/utils \
    $(EYESEE_MPP_INCLUDE)/middleware/include/media \
    $(EYESEE_MPP_INCLUDE)/middleware/include/media/utils \
    $(EYESEE_MPP_INCLUDE)/middleware/include \
    $(EYESEE_MPP_INCLUDE)/middleware/media/include \
    $(EYESEE_MPP_INCLUDE)/middleware/media/include/utils \
    $(EYESEE_MPP_INCLUDE)/middleware/media/include/component \
    $(EYESEE_MPP_INCLUDE)/middleware/config \
    $(EYESEE_MPP_INCLUDE)/system/public/include \
    $(EYESEE_MPP_INCLUDE)/system/private/rtsp/IPCProgram/interface \
    $(EYESEE_MPP_INCLUDE)/middleware \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/libisp/include \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/libisp/include/V4l2Camera \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/libisp/include/device \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/libisp/isp_tuning \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/include_muxer \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/include_FsWriter \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/include_stream \
    $(EYESEE_MPP_INCLUDE)/middleware/media/LIBRARY/libcedarc/include \
    $(STAGING_DIR)/usr/include/libcedarc/include \
    $(STAGING_DIR)/usr/include/libcedarc/base/include \
    $(STAGING_DIR)/usr/include/libawaiisp \
    $(STAGING_DIR)/usr/include/libisp/include \
    $(STAGING_DIR)/usr/include/libisp/include/V4l2Camera \
    $(STAGING_DIR)/usr/include/libisp/include/device \
    $(STAGING_DIR)/usr/include/libisp/isp_tuning \
    $(STAGING_DIR)/usr/include/libisp/isp_manage \
    $(STAGING_DIR)/usr/include/libisp \
    $(LINUX_USER_HEADERS)/include/bsp \
    $(LINUX_USER_HEADERS)/include/bsp/linux \
    $(LIBPEER_DIR)/include \
    $(LIBPEER_DIR)/src \
    $(LINUX_USER_HEADERS)/include \
    $(STAGING_DIR)/usr/include/eyesee-mpp/system/private/rtsp/groupsock \
    $(STAGING_DIR)/usr/include/eyesee-mpp/system/private/rtsp/liveMedia \
    $(STAGING_DIR)/usr/include/eyesee-mpp/system/private/rtsp/BasicUsageEnvironment \
    $(PLAT_RTSP)/groupsock/include \
    $(PLAT_RTSP)/liveMedia/include \
    $(PLAT_RTSP)/BasicUsageEnvironment/include \
    $(PLAT_RTSP)/UsageEnvironment/include \
    $(PLAT_RTSP)/IPCProgram/interface

LIB_SEARCH_PATHS := \
    $(LIBPEER_BUILD)/src \
    $(LIBPEER_BUILD)/dist/lib \
    $(EYESEE_MPP_LIBDIR) \
    $(STAGING_DIR)/usr/lib

# Generate -I flags
inc_paths := $(addprefix -I,$(INCLUDE_DIRS))

# Capture command-line flags and extend with our includes
LOCAL_CXXFLAGS := $(CXXFLAGS) $(inc_paths) \
    -fPIC -fno-rtti -Wall -Wno-unused-variable -Wno-unused-function -Wno-error -Wno-error=format-security -Wno-error=parentheses -fpermissive
LOCAL_LDFLAGS := $(LDFLAGS)

# Static libraries - comprehensive list to satisfy libaw_mpp.a transitive deps
# libaw_mpp.a is monolithic and references audio/demuxer/AEC/etc internally
#
# ORDER MATTERS: libvenc_common.a and libvdecVcs.a both define the vcsCreate/
# vcsDestroy/vcu* family (encoder-side and decoder-side copies of the same
# VeCoreScheduler code, each with its own pVcsGloblaCxt singleton). The
# wildcard is alphabetical, which puts vdecVcs first: the encoder init path
# then binds the DECODER's vcsCreate (it stores the dec singleton) while
# vcsSetFrameRegBufSize reads the enc singleton — pVcsGloblaCxt stays NULL,
# the codec context is left half-initialized and VEncChn0 segfaults in
# free() (bench 2026-09-18, confirmed by LD_PRELOAD crash dump: crash pc in
# libc free, ra in vcsSetFrameRegBufSize, s7 == 0x360 == NULL+864).
# Link the whole venc family before the vdec family so the encoder copies
# win; --allow-multiple-definition silently hides the conflict otherwise.
VENC_FAMILY := venc_common venc_base venc_h264 venc_h265 venc_jpeg \
               vencoder videoengine VE vdecVcs vdecoder

LOCAL_STATIC_LIBS := \
    $(patsubst lib%.a,%,$(notdir $(wildcard $(EYESEE_MPP_LIBDIR)/*.a))) \
    $(VENC_FAMILY) \
    $(filter-out $(VENC_FAMILY),$(patsubst lib%.a,%,$(notdir $(wildcard $(STAGING_DIR)/usr/lib/*.a))))

# Shared libraries
LOCAL_SHARED_LIBS := \
    libpthread \
    libstdc++ \
    libasound \
    liblog

empty :=
space := $(empty) $(empty)

LOCAL_BIN_LDFLAGS := $(LOCAL_LDFLAGS) \
    $(patsubst %,-L%,$(LIB_SEARCH_PATHS)) \
    -Wl,-rpath-link=$(subst $(space),:,$(strip $(LIB_SEARCH_PATHS))) \
    -Wl,-rpath=/usr/lib/eyesee-mpp -Wl,-rpath=/usr/lib \
    -Wl,--allow-multiple-definition \
    -Wl,-Bstatic \
    -Wl,--start-group $(foreach n, $(LOCAL_STATIC_LIBS), -l$(patsubst lib%,%,$(patsubst %.a,%,$(notdir $(n))))) -Wl,--end-group \
    -Wl,-Bdynamic \
    $(foreach y, $(LOCAL_SHARED_LIBS), -l$(patsubst lib%,%,$(patsubst %.so,%,$(notdir $(y))))) \
    -lm

TARGET = media-pipeline

.PHONY: all clean

all: $(TARGET)

media_pipeline.o: media_pipeline.cpp
	$(CXX) $(LOCAL_CXXFLAGS) -c -o $@ $<

shim.o: shim.c
	$(CC) $(LOCAL_CXXFLAGS) -c -o $@ $<

vendor/ourip.o: vendor/ourip.cpp
	$(CXX) $(LOCAL_CXXFLAGS) -c -o $@ $<

vendor/UnicastVideoMediaSubsession.o: vendor/UnicastVideoMediaSubsession.cpp
	$(CXX) $(LOCAL_CXXFLAGS) -c -o $@ $<

vendor/GroupsockHelper.o: vendor/GroupsockHelper.cpp
	$(CXX) $(LOCAL_CXXFLAGS) -c -o $@ $<

vendor/webrtc.o: vendor/webrtc.c vendor/webrtc.h
	$(CC) $(LOCAL_CXXFLAGS) -c -o $@ $<

recorder.o: recorder.c recorder.h recorder_priv.h
	$(CC) $(LOCAL_CXXFLAGS) -c -o $@ $<

rec_audio.o: rec_audio.c recorder_priv.h
	$(CC) $(LOCAL_CXXFLAGS) -c -o $@ $<

snapshot.o: snapshot.c snapshot.h
	$(CC) $(LOCAL_CXXFLAGS) -c -o $@ $<

jpeg_probe.o: jpeg_probe.c
	$(CC) $(LOCAL_CXXFLAGS) -c -o $@ $<

jpeg_probe: jpeg_probe.o
	$(CXX) $(LOCAL_LDFLAGS) -o $@ jpeg_probe.o $(LOCAL_BIN_LDFLAGS) -lglog

$(TARGET): media_pipeline.o shim.o recorder.o rec_audio.o snapshot.o vendor/ourip.o vendor/UnicastVideoMediaSubsession.o vendor/GroupsockHelper.o vendor/webrtc.o
	$(CXX) $(LOCAL_LDFLAGS) -o $@ media_pipeline.o recorder.o rec_audio.o snapshot.o vendor/ourip.o vendor/UnicastVideoMediaSubsession.o vendor/GroupsockHelper.o shim.o vendor/webrtc.o $(LIBPEER_LIBS) $(LOCAL_BIN_LDFLAGS)

clean:
	rm -f $(TARGET)
