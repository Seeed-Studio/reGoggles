# samd21-irq-test (bench only)

Proves the standard Linux interrupt path for MODULE2 v2.3: each expansion
GPIO is a requested IRQ, `irq_set_type()` selects its edge, the driver's
irqchip arms that line in the SAMD21, and PH6 dispatches the matching child
IRQ. Not part of the image.

## Build

The module must match the running kernel. Point `KDIR` at the SDK's kernel
build tree and use the image's toolchain:

```sh
make KDIR=<sdk>/out/v861s/linux-6.6 CROSS_COMPILE=<toolchain>-
```

## Run on the board

Find the gpiochip base by label, then load the module:

```sh
base=$(for d in /sys/class/gpio/gpiochip*; do
         [ "$(cat $d/label)" = "samd21-bridge" ] && cat $d/base
       done)
insmod samd21-irq-test.ko base=$base lines=0xff edge=2
```

`edge`: 0 rising, 1 falling, 2 both. The driver's irqchip now owns the
edges of the requested lines; the debug page shows the resulting masks.

Enable aggregation (page: **启用全部 8 路**, or):

```sh
echo 1 > /sys/bus/i2c/devices/1-0021/intfwd_enable
```

Toggle a line (jumper to GND/3V3, or the page's per-line **触发**), then:

```sh
dmesg | grep samd21-irq-test
cat /sys/bus/i2c/devices/1-0021/intfwd_line_count
cat /sys/bus/i2c/devices/1-0021/intfwd_pending
```

`rmmod samd21-irq-test` prints the per-line handler counts and releases the
IRQs; the driver then clears their masks.
