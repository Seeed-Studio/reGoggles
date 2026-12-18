# Platform

reGoggles runs on the Allwinner V861 SoC (`sun252iw1p1`) with Linux 6.6 and
an rv64 + musl lp64d userspace.

| Item | Value |
| --- | --- |
| SoC | Allwinner V861 (`sun252iw1p1`) |
| Architecture | rv64, musl lp64d |
| Kernel | Linux 6.6 |
| Memory | 71 MB system memory |
| Storage | eMMC with A/B system slots and a user-data partition |
| SDK | Tina V861, `ipc-v861-tina-v1.1-release` |
| Board identifier | `regoggles` |
| Base ABI | ELF64 RISC-V, `/lib/ld-musl-riscv64.so.1` |

The firmware is an overlay on an external Tina SDK. The SDK release and
vendor-patch contract are recorded in
`sdk-version.txt`. See
[SDK overlay](/development/tina-sdk-overlay) for how the overlay is
applied.

## Subsystems

- **Cameras:** built-in camera and external camera module on expansion port 1
- **IMUs:** on-board IMU and external-module IMU
- **Audio:** microphone array and speaker via the companion chip
- **ToF:** optional depth module on expansion port 2
- **Expansion:** camera module on port 1; ToF or I/O expansion module on port 2
- **Connectivity:** 2.4 GHz Wi-Fi only (no 5 GHz support), Bluetooth Low Energy, USB NCM with adb debugging by default
- **Companion chip:** Bluetooth, buttons, audio codec, and power control
  accessed through kernel drivers

See [Hardware](/start/hardware) and
[Expansion](/reference/hardware/expansion-io).
