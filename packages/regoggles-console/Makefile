include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-console
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

# ./web is the regoggles-web project, maintained in this repository; the
# build runs on a copy, so node_modules never lands in the tree. node and
# npm are the build host's own (the SDK has none).

define Package/regoggles-console
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles user console (regoggles-web)
endef

define Package/regoggles-console/description
  The console users see at /: the regoggles-web single page application
  (Vite + React), built here and served by regogglesd.
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./web/. $(PKG_BUILD_DIR)/
endef

define Build/Compile
	cd $(PKG_BUILD_DIR) && npm ci --prefer-offline --no-audit --no-fund && npm run build
endef

define Package/regoggles-console/install
	$(INSTALL_DIR) $(1)/usr/share/regoggles/console
	$(CP) $(PKG_BUILD_DIR)/dist/. $(1)/usr/share/regoggles/console/
endef

$(eval $(call BuildPackage,regoggles-console))
