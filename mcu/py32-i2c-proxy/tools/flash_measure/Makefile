# flash_measure — one-off on-chip flash measurements for the bootloader design
# (PY32F031K28U7). Flashed over SWD only; never shipped.
ROOT    = ../..
BUILD   = build
TARGET  = flash_measure
PREFIX  = arm-none-eabi-
CC      = $(PREFIX)gcc
AS      = $(PREFIX)gcc -x assembler-with-cpp
CP      = $(PREFIX)objcopy
NM      = $(PREFIX)nm
SZ      = $(PREFIX)size

CPU     = -mcpu=cortex-m0plus -mthumb
C_DEFS  = -DPY32F031x8
C_INC   = -I. -I$(ROOT)/vendor/device -I$(ROOT)/vendor/CMSISInclude
CFLAGS  = $(CPU) $(C_DEFS) $(C_INC) -Os -g3 -Wall -Wextra \
          -ffunction-sections -fdata-sections -fno-common -MMD -MP
ASFLAGS = $(CPU) $(C_DEFS) -g3
LDFLAGS = $(CPU) -T$(ROOT)/link/boot.ld -specs=nano.specs -lc -lnosys \
          -Wl,-Map=$(BUILD)/$(TARGET).map,--cref,--gc-sections

OBJS    = $(BUILD)/flash_measure.o $(BUILD)/system_py32f031.o $(BUILD)/startup_py32f031xx.o

.PHONY: all clean

all: $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).hex $(BUILD)/$(TARGET).bin size
	@$(NM) $(BUILD)/$(TARGET).elf | grep -E ' g_res$$| ram_copy$$'

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(CC) $(OBJS) $(LDFLAGS) -o $@

$(BUILD)/$(TARGET).hex: $(BUILD)/$(TARGET).elf
	$(CP) -O ihex $< $@

$(BUILD)/$(TARGET).bin: $(BUILD)/$(TARGET).elf
	$(CP) -O binary -S $< $@

size: $(BUILD)/$(TARGET).elf
	$(SZ) $(BUILD)/$(TARGET).elf

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD)/system_py32f031.o: $(ROOT)/vendor/device/system_py32f031.c
	@mkdir -p $(dir $@)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD)/startup_py32f031xx.o: $(ROOT)/vendor/device/startup_py32f031xx.s
	@mkdir -p $(dir $@)
	$(AS) -c $(ASFLAGS) $< -o $@

clean:
	rm -rf $(BUILD)

-include $(wildcard $(BUILD)/*.d)
