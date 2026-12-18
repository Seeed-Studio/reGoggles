include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-sensord
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-sensord
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles sensor service (IMU point-read + high-rate stream)
  DEPENDS:=+libubus +libubox +ubusd
endef

define Package/regoggles-sensord/description
  regoggles.sensor (ported from the legacy EVT2-verified sensord):
  sensor.list / imu.read point reads, stream.start/stop with the
  high-rate ring over an AF_UNIX SEQPACKET socket (/var/regoggles/
  sensor-stream-<id>.sock), calib status/apply (calib partition
  mounted when available), sync.status. IIO-backed; boards without
  the IMU report it absent rather than failing.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/*.c -o $(PKG_BUILD_DIR)/regoggles-sensord \
		$(TARGET_LDFLAGS) -lubus -lubox -lm
endef

define Package/regoggles-sensord/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-sensord $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/sensord.init $(1)/etc/init.d/S52sensord
endef

$(eval $(call BuildPackage,regoggles-sensord))
