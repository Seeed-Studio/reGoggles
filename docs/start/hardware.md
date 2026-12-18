# Hardware

<img src="/images/main-unit.png" alt="reGoggles main unit" class="hero-image" />

## Main unit

| Item | Specification |
| --- | --- |
| SoC | Allwinner V881M3-WB2: multi-path video input, pre-encode AI-ISP, 4K H.265/H.264 encoding, 1 TOPS NPU, SiP with 128 MB DDR3 |
| | Wuqi-Micro WQ7036AX: always-on Bluetooth audio, noise reduction and voice wake-up, power-domain management |
| OS and software | Linux 6.6 (OpenWrt); open SDK and firmware in this repository |
| Main camera | 12 MP RGB camera |
| IMU | Main 6-DOF IMU |
| Audio | 3 microphones and 2 speakers |
| Storage | Onboard 64 GB eMMC |
| Wireless connectivity | Wi-Fi 6 (2.4 GHz only, no 5 GHz) and BLE 5.4 |
| Wired interfaces | USB Type-C |
| Expansion ports | Vision expansion port: MIPI CSI B for a second camera and IMU or custom modules. General expansion port: MIPI CSI B for ToF, SD card, or custom modules |
| Video and imaging | 1080p video streaming and 4K still capture |
| Power | Neck-worn power supply (under development; external power devices can be used) |
| Physical buttons | 3 buttons on one side: 1 power/wake and 2 function keys (shutter/mode, volume); mappings are software-configurable |

## Firmware platform

| Item | Value |
| --- | --- |
| SoC identifier | Allwinner V861 (`sun252iw1p1`) |
| Architecture | rv64, musl lp64d |
| Kernel | Linux 6.6 |
| Base SDK | Tina V861, `ipc-v861-tina-v1.1-release` |
| Board identifier | `regoggles` |

Board and kernel support live under `device/`, `bsp/`, `spl/`, `rtos/`,
`openwrt/`, and `platform/`. The SDK and vendor-patch versions are pinned in
`sdk-version.txt`.

## Inventory

- **Cameras:** built-in camera 0 and an external camera module on the vision
  expansion port. The external module is hot-pluggable.
- **IMUs:** an on-board IMU and a second IMU associated with the Vision
  Expansion Module.
- **Audio:** three microphone inputs and two speakers managed through the
  companion chip.
- **ToF:** an optional depth sensor on the general expansion port.
- **Expansion:** the vision expansion port accepts a camera module; the
  general expansion port accepts a ToF module or a general I/O expansion
  module. The two general-port options are mutually exclusive.
- **Connectivity:** 2.4 GHz Wi-Fi only (no 5 GHz support), Bluetooth Low
  Energy through the companion chip, USB NCM networking with adb debugging
  enabled by default.
- **Indicators:** a green status LED and a white camera/privacy LED that is lit
  while preview, photo capture, or recording is active.

See [Expansion modules](/reference/hardware/expansion-modules) for the module
lineup and licenses.

<div class="module-images">
  <figure>
    <img src="/images/expansion-modules.jpg" alt="General and Vision expansion modules" />
    <figcaption>Expansion modules — General I/O and Vision (second camera + IMU)</figcaption>
  </figure>
</div>

<Diagram
  src="/diagrams/hardware-ownership.svg"
  alt="Hardware ownership diagram mapping V861 cameras, IMUs, audio, ToF, expansion slots, Wi-Fi, storage, and LEDs to their owning services, and showing the companion chip interfaces"
  caption="Each hardware block has one direct owner. Companion-chip access is mediated by kernel drivers and shared through the documented service boundaries."
/>

The I/O expansion module provides GPIO, PWM, ADC, and a downstream I2C bus.
Query presence with `sys.peripherals` and `sys.modules` in the
[system API](/api/objects/system). Interface details are under
[Expansion](/reference/hardware/expansion-io).

## Dependencies

The image combines this overlay with the pinned Tina V861 SDK and the vendor
patch sets in `sdk-version.txt`. The SDK and patch
bundles are supplied separately under the vendor's terms.

For the build layout and commands, see
[Build](/start/build-from-source). Prebuilt companion and
expansion-module firmware is documented under
[Bundle](/reference/hardware/firmware-bundle).
