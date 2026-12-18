# py32-i2c-proxy — SPEC

Camera-2 I2C forward bridge and its bootloader: PY32F031K28U7 (Cortex-M0+,
64 KB flash / 8 KB RAM) standing between the V881's TWI1 and the camera-2
module (SC1220IOT + module EEPROM). Both cameras' sensors strap to 7-bit 0x10,
so camera-2 can never sit on TWI1 directly; the MCU answers TWI1 at **0x11**
and owns the sensor's local segment. The single source of truth for the
register map, the flash layout and the image format is `src/py32_proto.h`;
this file explains them.

## Why a mailbox and not a live alias

The sunxi drv-mode engine tolerates only ~1 ms of slave clock stretching and
its abort leaves this v1-IP slave driving SDA mid-byte — the whole bus
phantom-ACKs. A register-file slave answers from RAM at once: the host stages
a downstream transaction (target, lengths, bytes), arms it, and polls the
result. The sensor keeps its native address on the forwarded bus (the kernel
registers an i2c adapter for it, no address rewriting here).

## Wiring (owner, 2026-11-10)

| PY32 pin | AF | net | notes |
|---|---|---|---|
| PA9  | I2C1_SCL AF6 | V881 TWI1 SCL | board 2k pulls R665/666 |
| PA10 | I2C1_SDA AF6 | V881 TWI1 SDA | |
| PA2  | I2C2_SDA **AF11** | camera-2 local SDA | own 2k pull-ups on the module |
| PA3  | I2C2_SCL **AF11** | camera-2 local SCL | |
| PA13/PA14 | SWD | debug header | first flash / rescue |

Local segment residents: SC1220IOT @0x10 (16-bit register pointer, 8-bit data)
and the module EEPROM @0x50. TWI1 neighbours: camera-1 0x10, SAMD21 bridge
0x21, camera-1 EEPROM 0x50/0x58, ToF 0x52.

## Flash layout

64 KB, 4 KB erase sectors, 128 B program pages. A page program stalls the
whole core for ~1.1 ms and any erase for ~3.9 ms (measured 2026-12-09) — even
code running from RAM.

| region | address | size |
|---|---|---|
| bootloader | `0x08000000` | 8 KB (sectors 0–1), never updated in the field |
| slot A | `0x08002000` | 24 KB (sectors 2–7) |
| slot B | `0x08008000` | 24 KB (sectors 8–13) |
| spare | `0x0800E000` | 4 KB |
| metadata | `0x0800F000`, `0x0800F080` | two 128 B pages, used alternately |

The top 32 B of RAM (`0x20001FE0`) carry run-time facts across a reset
(lost at power-off): how long the last run lasted, whether it faulted, the
consecutive-hang counter, the watchdog-reset count.

### Image

A slot image is a 256-byte header page followed by the application linked at
slot base + 0x100 (vector table first). The header page is 256 bytes because
Cortex-M0+ `VTOR` ignores the low 8 address bits. Fields before the CRCs:
magic `0x50593349` ("I3YP"), layout 1, version (register 0x01), build id,
link base, payload length, payload CRC32, header CRC32 (CRC-32 reflected
0xEDB88320 over the first 24 bytes / the payload). An application is built
twice (`make app_a`, `make app_b`), one link per slot.

`tools/mkimage.py pack` writes the three files the host side knows:

| file | content |
|---|---|
| `py32-fw-<ver>-a.img` / `-b.img` | one slot image each |
| `py32-fw-<ver>-dual.bin` | 28 B container header (`0x50593344`, version, build, offsets/lengths) + slot A + slot B — what the image ships and `ota.py32.install` takes |
| `py32-fw-<ver>-prod.bin` | bootloader + slot A + the first metadata record — the SWD first flash at `0x08000000` |

### Metadata

One 14-byte record per page: magic, layout, active slot, sequence, state
(normal / trial), strikes, request (none / stay-in-bootloader / rollback),
previous slot, CRC-16/CCITT-FALSE. The page with the newer sequence and a good
CRC wins; an update erases the *other* page, programs and reads it back, so a
power loss during an update always leaves the previous record intact.

## Boot rules

1. The watchdog starts first (not when a debugger is attached).
2. Requests are consumed: "stay in the bootloader" keeps it there;
   "rollback" makes the other slot active on trial.
3. Accounting: on trial, every boot that follows an unfinished trial run is a
   strike (a power cycle counts too); three and the previous slot wins. A
   watchdog or HardFault reset after a run shorter than 60 s counts as a
   hang; three in a row and the other slot is tried.
4. The active slot is validated (magic, header CRC, vector table, payload
   CRC); when invalid the other one is — and made active if it runs.
5. With no valid image the bootloader stays and serves the upgrade at 0x11
   forever: the module can always be re-flashed over I2C.
6. Jump: `VTOR = slot base + 0x100`, MSP from the vector table.
7. The application confirms itself after 10 s up (trial → normal); the host
   may confirm earlier (`PY32_CMD_CONFIRM`).

## Register map (0x11)

8-bit register pointer; reads and writes auto-increment except where the
pointer **parks** (burst registers). Every register is answered from RAM.

### System block — application and bootloader

| reg | R/W | meaning |
|---|---|---|
| 0x00 | r | own address (0x11) |
| 0x01 | r | version: application `0x53`, bootloader `0x10` |
| 0x02–0x05 | r | build id, little-endian |
| 0x06 | r | b0 slot A valid, b1 slot B valid, b2 active = B, b3 in the bootloader, b4 trial |
| 0x07 | r | bootloader protocol version (`0x10`) |
| 0x08 | r | strikes |
| 0x09 | r | reset cause (`RCC_CSR >> 24`: b2 pin, b3 power, b4 software, b5 watchdog) |
| 0x0A | w | `0xB0` reset and stay in the bootloader · `0x01` confirm · `0x5A` boot the other slot at the next reset |

### Chip identity — application (fw 0x53 on)

| reg | R/W | meaning |
|---|---|---|
| 0x20–0x2B | r | the chip's 96-bit unique ID, as it sits at `UID_BASE` (0x1FFF0E00): three little-endian words, lowest byte first. A plain read, no command; older firmware and the bootloader answer 0xFF |

### Forward mailbox — application

| reg | R/W | meaning |
|---|---|---|
| 0x38 | w | downstream target address |
| 0x39 | w | write length (≤ 31; clears the write buffer) |
| 0x3A | w | read length (≤ 31) |
| 0x3B | w | write buffer, pointer parks; the last byte arms the transaction |
| 0x3C | w | `0x5A` arm (ignored unless something was staged — the kernel sends it after the auto-arm) |
| 0x3D | r | b0 busy, b1 done, b2 error |
| 0x3E | r | result length |
| 0x3F | r | result FIFO, read pointer parks: `[stat len data…]` in one read; never pops while busy |
| 0x40 | r/w | batch collector: `0x01` start, `0x5A` replay |
| 0x41/0x42 | r | collected entries lo/hi |
| 0x43 | w | batch buffer, pointer parks (≤ 1679 bytes) |
| 0xFE | w | `0x5A`: plain reset |

A downstream op runs in the main loop as two bus transactions with a STOP
between (write phase, then read phase): the clone master aborts its last
write byte on a repeated START.

### Diagnostics — application

| reg | r | meaning |
|---|---|---|
| 0x10–0x13 | | comparator re-arms, bus errors, arbitration lost, overrun |
| 0x14 | | watchdog resets since power-on |
| 0x15 | | seconds the previous run lasted |
| 0xF0/0xF1 | | uptime lo/hi |
| 0xF2/0xF3 | | forwarded ok lo/hi |
| 0xF4 | | forwarded errors |
| 0xF5 | | slave re-inits (watchdog, canary, idle) |
| 0xF6/0xF7 | | mailbox write / read transactions |
| 0xF8 | | reset cause (kept from fw 0.4C; also 0x09) |
| 0xF9 | | I2C2 nine-clock bus rescues |

### Upgrade block — bootloader only (the application reads 0xFF)

| reg | R/W | meaning |
|---|---|---|
| 0x50 | r | state: 0 idle, 1 erasing, 2 ready, 3 verifying, 4 done, 5 error |
| 0x51 | r | error: 1 state, 2 size, 3 flash, 4 incomplete, 5 header, 6 wrong slot, 7 CRC |
| 0x52–0x55 | r | next write offset |
| 0x56–0x59 | w | image length including the header |
| 0x5A | w | command: 1 begin, 2 finalize, 3 abort, 4 activate, 5 flash |
| 0x5B | w | data burst into the page buffer (≤ 128 B), pointer parks |
| 0x5C–0x5F | w | the host's CRC32, checked again at finalize |
| 0x60 | r | bytes in the page buffer |
| 0x62 / 0x63 | r | pacing: 4 ms / 10 ms |

Rules: only the inactive slot is written; flash work happens in the main loop
between transactions; finalize = read-back + payload CRC + the header's link
base must equal the target slot + the vector table must sit inside it;
activate = one metadata write, then reset. **Pacing:** the core stalls during
flash work and the slave stretches SCL until the ISR runs — longer than the
sunxi master tolerates. The host therefore stays off the bus for 4 ms after a
flash command and polls at most every 10 ms while the slot is erased (the
kernel driver holds the bus mutex meanwhile). In the bootloader with a valid
active image and 30 s without upgrade traffic the module resets into the
application by itself; with no valid image it stays.

**Silence between transactions is part of the protocol too:** the slave resets
its address comparator at every STOP (see the first trap) and is blind for
15-20 µs after it. The host keeps at least `PY32_T_STOP_US` (100 µs) between
its own transfers; the kernel driver enforces it. The bootloader flashed before
2026-12-09 still carries the older "after 2 ms of idle" rule — upgrade traffic
never starts inside that window (4 ms / 10 ms pacing above), so it is left as
it is: the bootloader is never updated in the field.

## Host side

- Kernel driver `bsp/drivers/misc/py32-i2c-bridge`: sysfs on `1-0011` —
  `fw_state`, `fw_version`, `chip_id` (the unique ID as 24 hex digits; `-ENXIO` on
  firmware without the register and in the bootloader), `diag`, `stats`, `ota_status`, `ota_data` (binary
  page), `ota_cmd` (`begin <size> <crc>` / `flash` / `finalize` / `activate` /
  `abort`), `ctl` (`stay` / `confirm` / `rollback` / `abort` / `reset`). While the MCU is
  in its bootloader the forward bus answers `-ENXIO` and every attempt
  re-checks the version register, so the bus reopens by itself. Transient TWI
  failures come back as `-EAGAIN` so the i2c core really retries. Every
  transfer goes through one function that keeps `PY32_T_STOP_US` of silence
  after the previous one.
- otad: `ota.py32.status`, `ota.py32.install {path}`, `ota.py32.rollback`,
  `ota.cancel`, `ota.progress` target `py32` (contract:
  `docs/api/objects/ota.md`, implementation `packages/regoggles-otad/src/py32_ota.c`).
  Done means the new application confirmed itself; an image that dies reads
  "rolled back".
- `tools/bench/py32-ota.sh`: the same sequence from the shell.
  `tools/bench/py32-ota-check.sh`: upgrade + failure injection.

## Traps (do not repeat)

- **Clone-IP address comparator defect (2026-11-10, LA-proven): after ONE
  addressed transaction the slave ACKs EVERY address on the bus.** Not
  software: reproduced with a pure-hardware no-IRQ build. Fix: PE off/on
  cycle at every STOP, in the STOP interrupt — while the comparator is dirty
  the slave ACKs foreign addresses as well, so the reset must follow the
  transaction at once. The reset blinds the slave for 15-20 µs: the host keeps
  `PY32_T_STOP_US` of silence after each of its transfers.
- **Never move that reset to "after N ms of idle".** It was "after 2 ms" from
  2026-11-10 to 2026-12-09: the ms-tick check fires somewhere in 1.0-2.0 ms of
  real idle, and a host START racing the reset is lost (sunxi log: `Timeout
  when sending 9th SCL clk`, `drv:0x1 eng:0x20`) — 1.7 % of the STARTs in that
  window. Trace-proven by moving the threshold to 4 ticks: the failures moved
  to 3-4 ms. For those 1-2 ms the slave also ACKed every other device on the
  bus (the neighbour camera's register writes). With the reset at STOP and
  100 µs of host silence: 0 failures in ~9000 transactions over every gap
  range, 0 in 55540 back-to-back reads.
- **The re-arm must never land inside a transaction.** Until 2026-12-09 the
  idle stamp was the transaction START: a 129-byte burst lasts 3 ms, so the
  main loop re-armed the comparator mid-burst and killed it after ~44 bytes.
  Every byte stamps now and a live transaction is never touched.
- **`CR1.ACK` must be written after `PE` is already 1, in a separate store.**
  A single `CR1 = PE|ACK` leaves ACK = 0 (the PE 0→1 transition eats the
  ACK bit) and the slave never answers its address.
- **I2C2 on PA2/PA3 is AF11, not AF10** (AF hunt on silicon; the datasheet
  PDF's AF-table column parse misleads).
- **A master-only I2C peripheral must not set `CR1.ACK`**: with OAR1 at 0
  and the comparator defect it phantom-ACKs its own master's traffic.
- **`VTOR` has 256-byte granularity**: the vector table must sit on a
  256-byte boundary (2026-12-09: a table at slot base + 0x20 was really read
  from slot base — SysTick vector 0 → jump to 0 → lockup).
- **No `DBGMCU` writes**: a blind RMW into the debug block is the prime
  suspect for the SWD port wedging after boot (2026-11-17). The watchdog is
  kept flashable by not starting it when a debugger is attached
  (`DHCSR.C_DEBUGEN`) — which also means a module stays unprotected after an
  SWD flash until it is power-cycled or reset without the debugger.
- **Erase and program stall the whole core**, RAM code included: the host
  must stay off the bus meanwhile (pacing above).
- The flash controller's timing registers are loaded from the factory table
  at `0x1FFF0F6C` (entry 4 = HSI 24 MHz); the reset defaults happen to match.
- J-Link Commander knows no PY32 parts — flash through pyOCD with the
  committed Puya DFP pack (pyOCD drives a J-Link probe directly, also over
  usbip).
- The K-suffix ordering trap: K28U7 = QFN32 **4x4 Pinout2**, a different
  ballout and body than K1xUx QFN32 (5x5) Pinout1.

## Layout of this tree

- `src/py32_proto.h` — register map, flash layout, image and metadata formats
- `src/boot_main.c` — bootloader: validation, accounting, upgrade service
- `src/main.c` — application: mailbox, batch collector, forward engine, confirm
- `src/i2c_slave.c`, `src/sys.c` — I2C1 slave stack and clock / watchdog, shared
- `src/boot_meta.c`, `src/flash.c`, `src/crc.c` — metadata, bare-register flash, CRCs
- `link/boot.ld`, `link/app_a.ld`, `link/app_b.ld` — one script per image
- `vendor/` — OpenPuya/PY32F031_Firmware (BSD-3, see PROVENANCE): CMSIS
  headers, device headers, system file, GCC startup; no HAL/LL sources compiled
- `tools/mkimage.py` — packs the images; `tools/flash_measure/` — the on-chip
  flash measurements; `tools/py32_stress.c` — the rv64 mailbox stress harness

Build: `make` (bootloader, both applications, packed images), `make tests`
(test images: another version, dies at boot, dies at 11 s, wrong slot, bad
CRC), `make flash-prod` (first flash over SWD with pyOCD). The toolchain is
`arm-none-eabi-gcc` 13.2 or later.
Only the one latest flashable snapshot is kept under `prebuilt/`.
