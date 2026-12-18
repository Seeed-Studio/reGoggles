# py32-i2c-proxy — bare-metal Makefile (arm-none-eabi-gcc, no HAL/LL sources)
# Target: PY32F031K28U7 (QFN32, 64K flash / 8K SRAM) — define PY32F031x8.
# Three images from one tree: the bootloader (0x08000000) and the application
# linked for slot A and for slot B. Layout and register map: src/py32_proto.h.
#
#   make                 bootloader + both applications + packed images
#   make tests           test images (version 0x51, dies at boot, dies at 11 s,
#                        wrong slot, bad crc) under build/tests/
#   make FW_VERSION=0x51 images   another version of the normal images
#
# Vendor provenance: vendor/PROVENANCE (OpenPuya/PY32F031_Firmware, BSD-3).

BUILD   := build
PREFIX  := arm-none-eabi-
CC      := $(PREFIX)gcc
AS      := $(PREFIX)gcc -x assembler-with-cpp
CP      := $(PREFIX)objcopy
NM      := $(PREFIX)nm
SZ      := $(PREFIX)size

FW_VERSION ?= 0x53
TV         ?= 0x51
FW_HEX     := $(shell printf '%02x' $(FW_VERSION))
TV_HEX     := $(shell printf '%02x' $(TV))
BUILD_ID  ?= $(shell git rev-parse --short=8 HEAD 2>/dev/null || echo 00000000)

CPU     := -mcpu=cortex-m0plus -mthumb
C_DEFS  := -DPY32F031x8 -DPY32_BUILD_ID=0x$(BUILD_ID)
C_INC   := -Isrc -Ivendor/device -Ivendor/CMSISInclude
CFLAGS  := $(CPU) $(C_DEFS) $(C_INC) -Os -g3 -Wall -Wextra \
           -ffunction-sections -fdata-sections -fno-common -MMD -MP
ASFLAGS := $(CPU) $(C_DEFS) -g3
LDFLAGS := $(CPU) -specs=nano.specs -lc -lnosys -Wl,--cref,--gc-sections

.DEFAULT_GOAL := all

COMMON  := src/i2c_slave.c src/sys.c src/boot_meta.c src/flash.c src/crc.c \
           vendor/device/system_py32f031.c vendor/device/startup_py32f031xx.s

# IMAGE name, main source, linker script, extra defines
define IMAGE_RULES
OBJS_$(1) := $$(addprefix $(BUILD)/$(1)/,$$(addsuffix .o,$$(notdir $$(basename $(COMMON) $(2)))))
$(BUILD)/$(1)/%.o: src/%.c
	@mkdir -p $$(@D)
	$$(CC) -c $$(CFLAGS) -DPY32_FW_VERSION=$(if $(5),$(5),$(FW_VERSION)) $(4) $$< -o $$@
$(BUILD)/$(1)/system_py32f031.o: vendor/device/system_py32f031.c
	@mkdir -p $$(@D)
	$$(CC) -c $$(CFLAGS) -DPY32_FW_VERSION=$(if $(5),$(5),$(FW_VERSION)) $(4) $$< -o $$@
$(BUILD)/$(1)/startup_py32f031xx.o: vendor/device/startup_py32f031xx.s
	@mkdir -p $$(@D)
	$$(AS) -c $$(ASFLAGS) $$< -o $$@
$(BUILD)/$(1).elf: $$(OBJS_$(1)) link/$(3)
	$$(CC) $$(OBJS_$(1)) $$(LDFLAGS) -Tlink/$(3) -Wl,-Map=$(BUILD)/$(1).map -o $$@
$(BUILD)/$(1).bin: $(BUILD)/$(1).elf
	$$(CP) -O binary -S $$< $$@
.PHONY: $(1)
$(1): $$(BUILD)/$(1).bin
endef

$(eval $(call IMAGE_RULES,boot,src/boot_main.c,boot.ld,,))
$(eval $(call IMAGE_RULES,app_a,src/main.c,app_a.ld,-DAPP_SLOT_BASE=0x08002000u,))
$(eval $(call IMAGE_RULES,app_b,src/main.c,app_b.ld,-DAPP_SLOT_BASE=0x08008000u,))
$(eval $(call IMAGE_RULES,t_a,src/main.c,app_a.ld,-DAPP_SLOT_BASE=0x08002000u,$(TV)))
$(eval $(call IMAGE_RULES,t_b,src/main.c,app_b.ld,-DAPP_SLOT_BASE=0x08008000u,$(TV)))
$(eval $(call IMAGE_RULES,hb_a,src/main.c,app_a.ld,-DAPP_SLOT_BASE=0x08002000u -DPY32_TEST_HANG_BOOT,$(TV)))
$(eval $(call IMAGE_RULES,hb_b,src/main.c,app_b.ld,-DAPP_SLOT_BASE=0x08008000u -DPY32_TEST_HANG_BOOT,$(TV)))
$(eval $(call IMAGE_RULES,h11_a,src/main.c,app_a.ld,-DAPP_SLOT_BASE=0x08002000u -DPY32_TEST_HANG_S=11,$(TV)))
$(eval $(call IMAGE_RULES,h11_b,src/main.c,app_b.ld,-DAPP_SLOT_BASE=0x08008000u -DPY32_TEST_HANG_S=11,$(TV)))

MK      := python3 tools/mkimage.py
BID     := 0x$(BUILD_ID)
IMG     := $(BUILD)/py32-fw-$(FW_HEX)

.PHONY: all images tests size clean flash-prod

all: boot app_a app_b images

images: boot app_a app_b
	$(MK) pack --version $(FW_VERSION) --build $(BID) \
	    --boot $(BUILD)/boot.bin --a $(BUILD)/app_a.bin --b $(BUILD)/app_b.bin \
	    --out $(IMG)
	$(SZ) $(BUILD)/boot.elf $(BUILD)/app_a.elf
	@mkdir -p prebuilt
	@cp $(IMG)-prod.bin prebuilt/py32-i2c-proxy-v$(FW_HEX)-prod.bin
	@ls prebuilt | grep -vx "py32-i2c-proxy-v$(FW_HEX)-prod.bin" | sed 's|^|prebuilt/|' | xargs -r rm -f

tests: t_a t_b hb_a hb_b h11_a h11_b
	mkdir -p $(BUILD)/tests
	$(MK) slot --version $(TV) --build $(BID) --slot a --app $(BUILD)/t_a.bin   --out $(BUILD)/tests/fw$(TV_HEX)-a.img
	$(MK) slot --version $(TV) --build $(BID) --slot b --app $(BUILD)/t_b.bin   --out $(BUILD)/tests/fw$(TV_HEX)-b.img
	$(MK) slot --version $(TV) --build $(BID) --slot a --app $(BUILD)/hb_a.bin  --out $(BUILD)/tests/hangboot-$(TV_HEX)-a.img
	$(MK) slot --version $(TV) --build $(BID) --slot b --app $(BUILD)/hb_b.bin  --out $(BUILD)/tests/hangboot-$(TV_HEX)-b.img
	$(MK) slot --version $(TV) --build $(BID) --slot a --app $(BUILD)/h11_a.bin --out $(BUILD)/tests/hang11-$(TV_HEX)-a.img
	$(MK) slot --version $(TV) --build $(BID) --slot b --app $(BUILD)/h11_b.bin --out $(BUILD)/tests/hang11-$(TV_HEX)-b.img
	$(MK) mutate --in $(BUILD)/tests/fw$(TV_HEX)-a.img --wrong-slot b --out $(BUILD)/tests/wrongslot-$(TV_HEX)-b.img
	$(MK) mutate --in $(BUILD)/tests/fw$(TV_HEX)-a.img --bad-crc     --out $(BUILD)/tests/badcrc-$(TV_HEX)-a.img
	$(MK) mutate --in $(BUILD)/tests/fw$(TV_HEX)-b.img --bad-crc     --out $(BUILD)/tests/badcrc-$(TV_HEX)-b.img
	@ls -l $(BUILD)/tests

size: $(BUILD)/boot.elf $(BUILD)/app_a.elf $(BUILD)/app_b.elf
	$(SZ) $(BUILD)/boot.elf $(BUILD)/app_a.elf $(BUILD)/app_b.elf

# first flash over SWD (pyOCD + the J-Link; erases the chip's first sectors)
flash-prod: images
	pyocd flash --pack vendor/Puya.PY32F0xx_DFP.1.2.6.pack -t py32f031x8 \
	    --base-address 0x08000000 $(IMG)-prod.bin

clean:
	rm -rf $(BUILD)

-include $(wildcard $(BUILD)/*/*.d)
