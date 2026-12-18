include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-console-debug
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-console-debug
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles debug console (internal)
  DEPENDS:=+regogglesd
endef

define Package/regoggles-console-debug/description
  The debug console (Vue single file) and the web terminal page, served
  by regogglesd behind an unlisted path. The console users see at / is
  regoggles-console.
endef

# Files only, no build step.
define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

define Package/regoggles-console-debug/install
	$(INSTALL_DIR) $(1)/usr/share/regoggles/console-debug/vendor
	$(INSTALL_DATA) ./files/console.html $(1)/usr/share/regoggles/console-debug/
	$(INSTALL_DATA) ./files/term.html $(1)/usr/share/regoggles/console-debug/
	$(INSTALL_DATA) ./files/vendor/* $(1)/usr/share/regoggles/console-debug/vendor/
endef

$(eval $(call BuildPackage,regoggles-console-debug))
