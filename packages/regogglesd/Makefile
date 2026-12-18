include $(TOPDIR)/rules.mk

PKG_NAME:=regogglesd
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=4

include $(INCLUDE_DIR)/package.mk

define Package/regogglesd
  SECTION:=lang
  CATEGORY:=Languages
  SUBMENU:=Python
  TITLE:=reGogglesd application layer (REST over ubus + WebSocket events)
  DEPENDS:=+python3-light +regoggles +regoggles-console
endef

# Pure-Python package, plain install (same rationale as regoggles-regoggles:
# the Py3Package machinery sits in Tina's vendored feed outside the
# buildroot).
define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
endef

define Package/regogglesd/install
	$(INSTALL_DIR) $(1)/usr/lib/python3.10/site-packages/regogglesd
	$(INSTALL_DIR) $(1)/etc/init.d
	$(CP) ./src/regogglesd/*.py $(1)/usr/lib/python3.10/site-packages/regogglesd/
	$(INSTALL_BIN) ./files/regogglesd.init $(1)/etc/init.d/S50regogglesd
endef

$(eval $(call BuildPackage,regogglesd))
