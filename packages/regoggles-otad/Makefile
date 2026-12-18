include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-otad
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-otad
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles OTA supervisor (regoggles.ota over SWUpdate)
  DEPENDS:=+libubus +libubox +ubusd +uboot-envtools +swupdate +libpthread
endef

define Package/regoggles-otad/description
  Supervisor over SWUpdate A/B OTA, ported from the legacy EVT2-verified
  otad: async ota.install.local (immediate install_id), ota.progress
  events on change, ota.cancel by process group, ota.status/list.local/
  rollback, boot auto-confirm (bootcount reset + gate kept armed). This
  port drives /sbin/swupdate directly and refuses installs on a cold
  U-Boot env (switch scripts missing — run ota-env-restore first).
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/otad.c $(PKG_BUILD_DIR)/wq_ota.c \
		$(PKG_BUILD_DIR)/py32_ota.c $(PKG_BUILD_DIR)/samd21_ota.c \
		$(PKG_BUILD_DIR)/mod_ota.c \
		-o $(PKG_BUILD_DIR)/regoggles-otad \
		$(TARGET_LDFLAGS) -lubus -lubox -lpthread
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) \
		$(PKG_BUILD_DIR)/bootguard.c \
		-o $(PKG_BUILD_DIR)/regoggles-bootguard \
		$(TARGET_LDFLAGS)
endef

define Package/regoggles-otad/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-otad $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-bootguard $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/otad.init $(1)/etc/init.d/S53otad
endef

$(eval $(call BuildPackage,regoggles-otad))
