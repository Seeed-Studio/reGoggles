include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-inputd
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-inputd
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles input service (key gateway, focus stack, inject)
  DEPENDS:=+libubus +libubox +ubusd
endef

define Package/regoggles-inputd/description
  regoggles.input (ported from the legacy EVT2-verified inputd):
  acquire/release/get.focus (LIFO focus stack), inject, keymap get/set,
  stats. Physical keys come from evdev scans of /dev/input — a board
  without wired buttons simply runs idle; the focus stack and inject
  paths remain exercisable over ubus. KEY_POWER long-press bypasses
  the stack to sysd.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/inputd.c -o $(PKG_BUILD_DIR)/regoggles-inputd \
		$(TARGET_LDFLAGS) -lubus -lubox
endef

define Package/regoggles-inputd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-inputd $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/inputd.init $(1)/etc/init.d/S52inputd
endef

$(eval $(call BuildPackage,regoggles-inputd))
