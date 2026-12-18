include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=3

include $(INCLUDE_DIR)/package.mk

define Package/regoggles
  SECTION:=lang
  CATEGORY:=Languages
  SUBMENU:=Python
  TITLE:=regoggles Python SDK (ubus -> Python API)
  DEPENDS:=+python3-light
endef

# Pure-Python package, plain install. The python3-package.mk machinery lives
# in Tina's vendored feed outside the buildroot ($(TOPDIR)/feeds/packages is
# not populated here), so byte-compiling via Py3Package is not available;
# the interpreter resolves these modules fine from site-packages, and the
# bench tracks the compile-at-import startup cost explicitly.
define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
endef

# python3-light 3.10 site-packages (this image; bump with the python feed)
define Package/regoggles/install
	$(INSTALL_DIR) $(1)/usr/lib/python3.10/site-packages/regoggles
	$(CP) ./src/regoggles/*.py $(1)/usr/lib/python3.10/site-packages/regoggles/
	$(INSTALL_DIR) $(1)/usr/share/regoggles/examples
	$(INSTALL_BIN) ./examples/*.py $(1)/usr/share/regoggles/examples/
endef

$(eval $(call BuildPackage,regoggles))
