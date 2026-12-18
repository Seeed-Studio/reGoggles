include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-tofd
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-tofd
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles ToF service (VL53L9CX depth zones via the VIN video node)
  DEPENDS:=+libubus +libubox +ubusd
endef

define Package/regoggles-tofd/description
  regoggles.tof: tof.status / tof.start {hz, sample_hz} / tof.stop,
  tof.record.start/stop/status (.rgtof v1), events tof.state and
  tof.samples; the latest frame is /tmp/regoggles-tof/frame.bin (served
  by the gateway as /v1/tof/frame.bin). The stream runs in a forked
  child that owns /dev/video4: the vendor VIN driver releases the node
  cleanly only on process exit.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/*.c -o $(PKG_BUILD_DIR)/regoggles-tofd \
		$(TARGET_LDFLAGS) -lubus -lubox
endef

define Package/regoggles-tofd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-tofd $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/tofd.init $(1)/etc/init.d/S47tofd
endef

$(eval $(call BuildPackage,regoggles-tofd))
