# Expansion

The device has two powered expansion ports. Port presence and power state are
reported by `sys.modules` and `sys.peripherals`.

| Port | Supported module |
| --- | --- |
| Port 1 | External camera module, including its IMU |
| Port 2 | ToF depth module **or** general I/O expansion module |

The two port-2 module types are mutually exclusive. Changing modules is
reported as an insertion/removal and power transition; active streams or
captures using a removed module end with a state or error event.

## Power

Each slot supports `off`, `on`, and `auto` through `sys.module.power`. The
`auto` action returns control to the companion chip, which powers a module
when it detects a supported device. An empty slot cannot be forced on.

## Module

The I/O expansion module provides:

- 8 GPIO lines with direction and level control, plus interrupt aggregation
  (edge masks, pending sources, counters) on firmware that supports it;
- 4 PWM channels with 8-bit duty control;
- 4 12-bit ADC channels on a 0–2.0 V range;
- a downstream I2C bus with scan support;
- optional BMP280/BME280 environmental sensor access.

Presence is reported by `io.status`. If the module is absent or its slot is
unpowered, hardware-access methods return `409 E_STATE`. Plugging the module
in restores the GPIO, PWM, ADC, and I2C interfaces without a reboot.

The public methods are listed under [regoggles.io](/api/objects/io), including
the `io.irq.*` methods that read, configure, clear, test, and reset the GPIO
interrupt aggregation. A finished I2C scan emits `io.scan.done`; slot
insertion, removal, and power changes emit `sys.module.1` and `sys.module.2`.

See [ToF](/guides/tof), [System API](/api/objects/system), and
[Events](/api/events).
