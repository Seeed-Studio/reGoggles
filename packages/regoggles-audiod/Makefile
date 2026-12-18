include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-audiod
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-audiod
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles audio service (WQ I2S link: audio-only session capture, playback)
  DEPENDS:=+libubus +libubox +ubusd +alsa-lib +alsa-utils
endef

define Package/regoggles-audiod/description
  regoggles.audio: audio.status / record.start {dir} / record.stop /
  audio.play {name | id} / play.stop / play.pause / play.resume /
  audio.list / audio.delete (music library in /mnt/UDISK/music). Captures the WQ I2S link (16 kHz 4-slot TDM)
  for sessions without a video track: audio.wav + audio.timing inside the
  session dir; a session with video gets its audio from media-pipeline.
  Publishes audio.state on every transition.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/audiod.c -o $(PKG_BUILD_DIR)/regoggles-audiod \
		$(TARGET_LDFLAGS) -lubus -lubox -lasound -lpthread -lm
endef

define Package/regoggles-audiod/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-audiod $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/audiod.init $(1)/etc/init.d/S53audiod
endef

$(eval $(call BuildPackage,regoggles-audiod))
