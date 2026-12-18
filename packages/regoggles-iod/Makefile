include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-iod
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-iod
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles IO extension module service (GPIO / PWM / ADC / I2C)
  DEPENDS:=+libubus +libubox +ubusd
endef

define Package/regoggles-iod/description
  regoggles.io for the SAMD21 IO module on slot 2: io.status,
  io.gpio.get/set (8 lines), io.pwm.get/set (4 channels), io.adc.read
  (4 channels), io.i2c.scan + io.i2c.scan.results (i2cdetect on the
  module's forwarded bus, event io.scan.done) and io.bmp280.read
  (pressure + temperature). Everything goes through the interfaces the
  samd21-bridge driver already exports (gpiochip / pwmchip / iio /
  samd21-bridge-fwd); a board without the module answers present=false.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -I$(CURDIR)/../regoggles/include \
		$(PKG_BUILD_DIR)/iod.c -o $(PKG_BUILD_DIR)/regoggles-iod \
		$(TARGET_LDFLAGS) -lubus -lubox
endef

define Package/regoggles-iod/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-iod $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/iod.init $(1)/etc/init.d/S55iod
endef

$(eval $(call BuildPackage,regoggles-iod))