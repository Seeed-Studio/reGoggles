include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-sysd
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-sysd
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles system service (sys/auth/wifi/bt/discovery)
  DEPENDS:=+libubus +libubox +ubusd +uboot-envtools
endef

define Package/regoggles-sysd/description
  regoggles.system (info/versions/temp/peripherals/leds/config/time.set/
  reboot/poweroff), regoggles.auth (shadow-backed login, roles, sessions),
  regoggles.network.wifi (scan/connect/radio/AP; the connect family is
  accepted-then-event and never blocks the loop), regoggles.bt (pairing
  window on the WQ companion) and regoggles.discovery (mDNS). Core modules ported deliberately from the legacy tree
  (EVT2-verified).
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/*.c -o $(PKG_BUILD_DIR)/regoggles-sysd \
		$(TARGET_LDFLAGS) -lubus -lubox -lcrypt
endef

define Package/regoggles-sysd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-sysd $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/regoggles-crashlog $(1)/usr/sbin/regoggles-crashlog
	$(INSTALL_BIN) ./files/sysd.init $(1)/etc/init.d/S25sysd
endef

$(eval $(call BuildPackage,regoggles-sysd))
