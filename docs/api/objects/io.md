# regoggles.io

Controls for the optional I/O expansion module on port 2. The module is
hot-pluggable and shares port 2 with the ToF module, so only one of the two
can be present at a time.

## Methods

| Method | Purpose |
| --- | --- |
| `io.status` | Module presence, firmware, GPIO, PWM, I2C, and scan state |
| `io.selfcheck` | Run a protocol-level module self-check |
| `io.gpio.get` / `io.gpio.set` | Read or drive the expansion GPIO lines |
| `io.pwm.get` / `io.pwm.set` | Read or set PWM duty values |
| `io.adc.read` | Read the raw and millivolt ADC values |
| `io.i2c.scan` / `io.i2c.scan.results` | Start or read a downstream I2C scan |
| `io.bmp280.read` | Read a BMP280/BME280 environmental sensor when present |
| `io.irq.get` | Read interrupt aggregation state: enabled flag, edge masks, pending sources, and counters |
| `io.irq.set` | Configure interrupt aggregation with `enabled`, `rise`, and `fall` |
| `io.irq.clear` | Clear pending interrupt sources (`mask`, default all) without touching counters |
| `io.irq.fire` | Raise interrupt sources (`mask`) without an edge, for path tests |
| `io.irq.reset` | Clear every pending source and counter of the interrupt aggregation |

## Hardware access

`io.status` reports presence, firmware build, GPIO direction and input state,
PWM duty values, downstream I2C state, and the last scan. `io.selfcheck` reads
the module's identity and firmware state directly and returns `ok: true` or a
diagnostic `error`.

The module exposes eight GPIO lines, four PWM channels (`duty` 0–255), four
12-bit ADC channels on a 0–2.0 V range, a downstream I2C bus, and optional
BMP280/BME280 sensor access. `io.gpio.set` supports a single line with
`{line, value}`, all eight lines with `{value}`, or a full direction/output
mask with `{dir, out?}`.

`io.i2c.scan` is asynchronous; completion emits `io.scan.done` and updates
`io.i2c.scan.results`.

On module firmware that supports interrupt forwarding, `io.irq.get` reports
the interrupt aggregation for the eight GPIO lines; `io.irq.get` returns
`supported: 0` on firmware without it. `io.irq.set` takes 8-bit `rise` and
`fall` masks (bit n = GPIO n) and an `enabled` flag (0 or 1). `io.irq.clear`
accepts an optional 8-bit `mask` and clears all pending sources when omitted;
`io.irq.fire` requires a non-zero `mask` and raises those source bits for path
testing; `io.irq.reset` clears every pending source and every counter.

## Errors

- `400 E_INVAL`: invalid line, duty value, mask, or scan argument.
- `409 E_STATE`: module absent, port unpowered, or hardware read unavailable.
- `501 E_NOT_SUPPORTED`: firmware does not expose the requested feature.

See [Expansion](/reference/hardware/expansion-io).
