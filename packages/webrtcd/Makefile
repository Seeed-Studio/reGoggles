# regoggles-webrtcd — WebRTC A/V bench service (libpeer, self-contained).
#
# Vendors the patched libpeer fork (base 5b849de + four reGoggles patches)
# in libpeer/ and builds it as
# static libs inside this package, then links the daemon against them.
# Deliberately ONE package: the SDK ships its own (unpatched) 'libpeer'
# package, so a separately-named feed library package collides in the
# feeds machinery — and the library never ships separately anyway (it is
# statically linked into the daemon).
include $(TOPDIR)/rules.mk

PKG_NAME:=regoggles-webrtcd
include $(CURDIR)/../regoggles/version.mk
# the product release is the single source (regoggles_version -> version.mk,
# setup.sh); PKG_RELEASE is this package's own revision (bump for a
# stand-alone ipk update of the same release)
PKG_VERSION:=$(REGOGGLES_PKG_VERSION)
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define Package/regoggles-webrtcd
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=reGoggles WebRTC A/V service (libpeer, bench source)
  DEPENDS:=+libc +libpthread
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) ./libpeer $(PKG_BUILD_DIR)/libpeer
endef

define Build/Compile
	# 1) libpeer: static libs via cmake with the OpenWrt toolchain
	( cd $(PKG_BUILD_DIR)/libpeer; \
	  rm -rf build; mkdir -p build; \
	  printf 'set(CMAKE_SYSTEM_NAME Linux)\nset(CMAKE_SYSTEM_PROCESSOR riscv64)\nset(CMAKE_C_COMPILER $(TARGET_CC))\nset(CMAKE_C_FLAGS "$(TARGET_CFLAGS) -fPIC")\nset(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)\nset(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)\n' > cross.cmake; \
	  $(STAGING_DIR_HOST)/bin/cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cross.cmake \
		-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DENABLE_TESTS=OFF; \
	  $(STAGING_DIR_HOST)/bin/cmake --build build --target peer -- -j$(nproc) )
	# 2) daemon: link the shim against the static libs
	$(TARGET_CC) $(TARGET_CFLAGS) -I$(CURDIR)/../regoggles/include -O2 \
		$(PKG_BUILD_DIR)/webrtcd.c -o $(PKG_BUILD_DIR)/regoggles-webrtcd \
		$(TARGET_LDFLAGS) -static \
		-I$(PKG_BUILD_DIR)/libpeer/include -I$(PKG_BUILD_DIR)/libpeer/src \
		-I$(PKG_BUILD_DIR)/libpeer/build/dist/include \
		$(PKG_BUILD_DIR)/libpeer/build/src/libpeer.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libusrsctp.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libsrtp2.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libmbedtls.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libmbedx509.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libmbedcrypto.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libtfpsacrypto.a \
		$(PKG_BUILD_DIR)/libpeer/build/dist/lib/libcjson.a \
		-lpthread -lm
endef

define Package/regoggles-webrtcd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/usr/share/regoggles/webrtc
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/regoggles-webrtcd $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/webrtcd.init $(1)/etc/init.d/S54webrtcd
endef

$(eval $(call BuildPackage,regoggles-webrtcd))
