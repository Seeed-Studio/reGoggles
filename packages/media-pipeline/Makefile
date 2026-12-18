include $(TOPDIR)/rules.mk
# kernel.mk include dropped: it hijacks the compile target in this tina tree
# (bench 2026-09-17: "Nothing to be done for compile"); LINUX_USER_HEADERS
# arrives on the make command line from the parent anyway

PKG_NAME:=media-pipeline
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

PKG_MAINTAINER:=regoggles

include $(INCLUDE_DIR)/package.mk

define Package/media-pipeline
  SECTION:=multimedia
  CATEGORY:=Multimedia
  TITLE:=reGoggles camera pipeline (media-pipeline, started by camerad)
  DEPENDS:=+eyesee-mpp-middleware +eyesee-mpp-private-rtsp +libstdcpp +regoggles-webrtcd +libAWIspApi
endef

define Package/media-pipeline/description
  media-pipeline: the camera process regoggles-camerad spawns per stream and
  per record (VI -> ISP -> encoder, RTSP / WebRTC sinks, the MP4 recorder
  with the audio track), built on the eyesee MPP framework.
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		ARCH="$(TARGET_ARCH)" \
		CC="$(TARGET_CC)" \
		CXX="$(TARGET_CXX)" \
		CFLAGS="$(TARGET_CFLAGS)" \
		CXXFLAGS="$(TARGET_CXXFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include" \
		LDFLAGS="$(TARGET_LDFLAGS)" \
		STAGING_DIR="$(STAGING_DIR)" \
		LINUX_USER_HEADERS="$(LINUX_DIR)/user_headers" \
		PLAT_RTSP="$(TOPDIR)/../../platform/allwinner/eyesee-mpp/system/private/rtsp" \
		LIBPEER_DIR="$(TOPDIR)/../package/regoggles/webrtcd/libpeer" \
		LIBPEER_BUILD="$(BUILD_DIR)/regoggles-webrtcd-$(REGOGGLES_PKG_VERSION)/libpeer/build" \
		all
endef

define Package/media-pipeline/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/media-pipeline $(1)/usr/bin/
endef

$(eval $(call BuildPackage,media-pipeline))
