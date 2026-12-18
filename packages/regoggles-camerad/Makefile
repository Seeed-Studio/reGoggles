include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-camerad
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-camerad
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles camera control plane (media supervision + ubus)
  DEPENDS:=+libubus +libubox +ubusd +alsa-lib
endef

define Package/regoggles-camerad/description
  regoggles.camera: camera.list/status, media-process supervision with
  respawn+backoff (process death is the only proven pipeline reset on
  this board), camera.stream.up/down events. C1 scope — see
  docs/guides/camera.md.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/*.c -o $(PKG_BUILD_DIR)/regoggles-camerad \
		$(TARGET_LDFLAGS) -lubus -lubox -lasound -lm
endef

define Package/regoggles-camerad/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-camerad $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/camerad.init $(1)/etc/init.d/S47camerad
endef

$(eval $(call BuildPackage,regoggles-camerad))
