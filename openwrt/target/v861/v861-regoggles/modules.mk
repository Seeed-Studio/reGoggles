#
# Copyright (C) 2015-2016 Allwinner
#
# This is free software, licensed under the GNU General Public License v2.
# See /build/LICENSE for more information.

# Board-specific kernel module packages for reGoggles.
#
# The kernel package Makefile includes this file last, after
# target/linux/v861-common/modules.mk, so anything defined here may depend on
# the platform packages that common already provides (kmod-vin-v4l2,
# kmod-vin-actuator, ...). Only modules that exist because of this board
# belong here; select the common ones in the target defconfig (pattern
# proven on the legacy evt2 board, legacy commit c1b5c59).

#----------------------SC1220IOT sensor----------------------
# Two SC1220IOT modules sit on MCSIA/MCSIB (sensor0/sensor1 in board.dts).
# The driver is this project's own — the vendor modules.mk only knows the
# sensors Allwinner ships, so without this package the camera comes up with
# a VIN core and no sensor, which reads as "camera does not work".
define KernelPackage/sensor-sc1220iot
	SUBMENU:=$(VIDEO_MENU)
	TITLE:=Sensor sc1220iot support (EVT2)
	DEPENDS:= +kmod-vin-v4l2
	FILES+=$(CONFIG_EXTERNAL_KERNEL_TREE)/bsp/drivers/vin/modules/sensor/sc1220iot_mipi.ko
	AUTOLOAD:=$(call AutoProbe,sc1220iot_mipi)
endef

define KernelPackage/sensor-sc1220iot/description
	Kernel module for the SC1220IOT MIPI sensor on the EVT2 camera modules.
	Registers with the V4L2 media graph provided by kmod-vin-v4l2.
endef

$(eval $(call KernelPackage,sensor-sc1220iot))

#----------------------VL53L9CX ToF----------------------
# VL53L9CX streams depth over MIPI CSI as a VIN sensor (MCSIB seat via
# TMUX646 Port B; legacy b378982 board-verified). RAW8 native frames on
# the vinc10/video4 raw-bypass pipe.
define KernelPackage/sensor-vl53l9
	SUBMENU:=$(VIDEO_MENU)
	TITLE:=VL53L9CX ToF sensor (reGoggles, ST vl53l9-0.15 port)
	DEPENDS:= +kmod-vin-v4l2
	FILES+=$(CONFIG_EXTERNAL_KERNEL_TREE)/bsp/drivers/vin/modules/sensor/vl53l9_mipi.ko
	AUTOLOAD:=$(call AutoProbe,vl53l9_mipi)
endef

define KernelPackage/sensor-vl53l9/description
	Kernel module for the VL53L9CX ToF sensor on the MCSIB seat (TMUX646
	Port B). Streams RAW8 depth frames through the VIN raw-bypass pipe.
endef

$(eval $(call KernelPackage,sensor-vl53l9))

#----------------------WQ7036AX companion SoC----------------------
# serdev client on uart2: keys->input, white LED->leds, audio->ASoC
# virtual codec on i2s0 (plain aplay/arecord), volume/mic->ALSA
# mixers, /dev/wq_bt payload chardev + /dev/wq_ota frame-level
# chardev. Legacy architecture note 2026-10-24.
define KernelPackage/wq7036
	SUBMENU:=$(VIDEO_MENU)
	TITLE:=WQ7036AX companion SoC driver (keys/LED/audio/BT/OTA)
	FILES+=$(CONFIG_EXTERNAL_KERNEL_TREE)/bsp/drivers/wq7036/wq7036.ko
	AUTOLOAD:=$(call AutoProbe,wq7036)
endef

define KernelPackage/wq7036/description
	serdev driver for the WQ7036AX companion SoC over uart2 at 1.5 Mbps.
endef

$(eval $(call KernelPackage,wq7036))

#----------------------SAMD21 IO bridge----------------------
# MODULE2 companion MCU on TWI1 @0x21: 8 gpio lines, 4 pwm channels,
# 4 IIO voltage channels, and the v2.1 downstream I2C forward adapter
# (dynamic bus number, e.g. i2c-3) for J9 devices. Legacy note: probe
# prints ID/VERSION first, an unseated module just fails probe.
define KernelPackage/samd21-bridge
	SUBMENU:=$(OTHER_MENU)
	TITLE:=SAMD21 MODULE2 IO bridge (gpio/pwm/adc/i2c-fwd)
	FILES+=$(CONFIG_EXTERNAL_KERNEL_TREE)/bsp/drivers/misc/samd21-bridge/samd21-bridge.ko
	AUTOLOAD:=$(call AutoProbe,samd21-bridge)
endef

define KernelPackage/samd21-bridge/description
	I2C driver for the SAMD21 companion MCU on the MODULE2 connector.
endef

$(eval $(call KernelPackage,samd21-bridge))

#----------------------LSM6DSV IMU----------------------
# Clean-room IIO driver for the ST LSM6DSVQTR 6-axis IMU: accel+gyro
# channels, 32-bit hw timestamp sysfs, DEN/FSYNC input on INT2 (camera
# XVS stamping). IMU1 @0x6B on TWI2 (INT2 on CSI0_FSYNC); IMU2 @0x6A
# stays disabled until its straps are adjudicated.
define KernelPackage/iio-lsm6dsv
	SUBMENU:=$(IIO_MENU)
	TITLE:=ST LSM6DSVQTR 6-axis IMU (accel+gyro, DEN/FSYNC)
	FILES+=$(CONFIG_EXTERNAL_KERNEL_TREE)/bsp/drivers/iio/imu/lsm6dsv/lsm6dsv.ko
	AUTOLOAD:=$(call AutoProbe,lsm6dsv)
endef

define KernelPackage/iio-lsm6dsv/description
	IIO driver for the LSM6DSVQTR IMU with camera FSYNC DEN stamping.
endef

$(eval $(call KernelPackage,iio-lsm6dsv))

#----------------------PY32 camera-2 I2C forward bridge----------------------
# PY32F031 on the camera-2 board speaks the SAMD21-v2.1 FWD mailbox at
# TWI1 0x11; the driver registers an i2c adapter for the sensor's local
# segment (native 0x10, alias-pinned bus number). Protocol:
# mcu/py32-i2c-proxy/SPEC.md; clone-IP traps documented there too.
define KernelPackage/py32-i2c-bridge
	SUBMENU:=$(OTHER_MENU)
	TITLE:=PY32F031 camera-2 I2C forward bridge (mailbox @0x11)
	FILES+=$(CONFIG_EXTERNAL_KERNEL_TREE)/bsp/drivers/misc/py32-i2c-bridge/py32-i2c-bridge.ko
	AUTOLOAD:=$(call AutoProbe,py32-i2c-bridge)
endef

define KernelPackage/py32-i2c-bridge/description
	Turns the PY32F031 mailbox on TWI1 into a standard i2c bus for the
	camera-2 sensor segment.
endef

$(eval $(call KernelPackage,py32-i2c-bridge))
