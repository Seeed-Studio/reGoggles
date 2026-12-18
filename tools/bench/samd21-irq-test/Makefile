# Bench-only module. Build against the kernel tree used by the image:
#   make KDIR=<sdk>/out/v861s/linux-6.6 CROSS_COMPILE=<toolchain>-
obj-m += samd21-irq-test.o

KDIR ?= /lib/modules/$(shell uname -r)/build
ARCH ?= riscv
CROSS_COMPILE ?= riscv64-unknown-linux-gnu-

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
