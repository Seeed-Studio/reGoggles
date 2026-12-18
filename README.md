<h1 align="center">🥽 reGoggles</h1>

<p align="center"><strong>Open Smart Goggles For Industrial AI Assistance</strong></p>

![reGoggles](docs/public/images/regoggles-hero.png)

<p align="center">
  <a href="#-community-program"><img src="https://img.shields.io/badge/status-Alpha%20%C2%B7%20Evaluation%20Model-orange" alt="Status: Alpha · Evaluation Model"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/software-Apache--2.0-blue" alt="Software: Apache-2.0"></a>
  <a href="https://ohwr.org/cern_ohl_w_v2.txt"><img src="https://img.shields.io/badge/expansion%20hardware-CERN--OHL--W--2.0-blue" alt="Expansion hardware: CERN-OHL-W-2.0"></a>
  <a href="#-contact-us"><img src="https://img.shields.io/badge/commercial-contact%20us-lightgrey" alt="Commercial: Contact us"></a>
</p>

<p align="center"><em>Open Source · Expandable · Industrial AI · Ego-Data Capture</em></p>

<p align="center">
  <a href="https://discord.gg/jb5qdrnAVU"><img src="https://img.shields.io/badge/Discord-Join%20Community-5865F2?logo=discord&logoColor=white" alt="Discord | Join Community"></a>
  <a href="docs/index.md"><img src="https://img.shields.io/badge/Documentation-Get%20Started-blue?logo=readthedocs&logoColor=white" alt="Documentation | Get Started"></a>
</p>

## 📑 Contents

- [📖 Introduction](#-introduction)
- [🛒 Get your reGoggles](#-get-your-regoggles)
- [🛠️ Community Program](#-community-program)
- [📸 Overview](#-overview)
- [⚙️ Hardware Specifications](#-hardware-specifications)
- [🧩 Expansion Modules](#-expansion-modules)
- [🧭 System overview](#-system-overview)
- [🗺️ Roadmap and Status](#-roadmap-and-status)
- [🔌 Control and data interfaces](#-control-and-data-interfaces)
- [📚 Documentation](#-documentation)
- [🙌 Acknowledgments and contributors](#-acknowledgments-and-contributors)
- [📄 License](#-license)
- [☎️ Contact us](#-contact-us)

## 📖 Introduction

reGoggles A1011 is an open, goggle-form wearable device for industrial AI
applications and first-person data capture. It integrates a 12 MP RGB camera,
three microphones, two speakers, a 6-axis IMU and two expansion ports. The
device supports synchronized video, audio and motion data capture, and connects
to edge AI systems, cloud AI services and custom applications through Wi-Fi,
BLE or USB-C.

reGoggles provides open firmware and an SDK for developers to build custom
capture, interaction and analysis workflows.

**Features:**

- 🥽 **Goggle form factor** — built for industrial environments
- 🧩 **Modular expansion** — two expansion ports
- 🎥 **Synchronized data** — synced video, audio, and IMU data
- 🧠 **Main chip and Bluetooth audio chip** — V881M3-WB2 for vision and WQ7036AX for Bluetooth audio and power
- 👋 **Hands-free interaction** — audio control keeps your hands on the work
- 📡 **Universal connectivity** — 2.4 GHz Wi-Fi and BLE
- 💾 **Local storage** — 64 GB onboard eMMC for extended recording
- 🛠️ **Open SDK and firmware** — no lock-in ecosystem

**What is open:**

- The main unit is **software-open**: firmware, SDK, and apps are fully open
  source. On the hardware side, the mechanical drawings and exposed interfaces
  are open; the BOM and PCB stay closed.
- The expansion modules are **fully open**, hardware and software alike, so
  you can read the code, design a module, and add the features you need.

## 🛒 Get your reGoggles

reGoggles is currently available through the **Evaluation Model** and **Early
Builder Program**. The official product page link will be added here after
launch.

| Model | Official Store | Other Channels |
| :--- | :--- | :--- |
| **reGoggles Evaluation Model** | Product page coming soon | [Join the Community Program](#-community-program) · [Community page](docs/project/community.md) |

## 🛠️ Community Program

<img src="docs/public/images/early-builder-program.jpg" alt="reGoggles Early Builder Program poster: opens December 24, 2026, closes January 20, 2027; Community Builder, Beta Tester, and KOL Reviewer tracks" width="100%" />

*Early Builder Program — opens Dec 24, 2026; closes Jan 20, 2027.*

reGoggles is at the Evaluation Model stage. We are running an **Early Builder
Program** for makers, developers, and industrial engineers. Join the program,
get an Early Builder Kit, and help shape what comes next.

Three ways to show up:

- 🏗️ **Community Builders** — Build and showcase your projects on reGoggles.
- 🧪 **Beta Testers** — Try it in real use cases, send us honest feedback.
- 🎤 **KOL Reviewers** — Publish reviews and teardowns for your audience.

Join the program on [Discord](https://discord.gg/jb5qdrnAVU), or read the
[Community page](docs/project/community.md).

## 📸 Overview

<img src="docs/public/images/main-unit.png" alt="reGoggles main unit" width="100%" />

*Main unit*

<img src="docs/public/images/expansion-modules.jpg" alt="General and Vision expansion modules" width="100%" />

*Expansion modules — General I/O and Vision (second camera + IMU)*

## ⚙️ Hardware Specifications

| Item | Specification |
| --- | --- |
| Main chip | Allwinner V881M3-WB2: multi-path video input, pre-encode AI-ISP, 4K H.265/H.264 encoding, 1 TOPS NPU, SiP with 128 MB DDR3 |
| Bluetooth audio chip | Wuqi-Micro WQ7036AX: always-on Bluetooth audio, noise reduction and voice wake-up, power-domain management |
| OS and software | Linux 6.6 (OpenWrt); open SDK and firmware on GitHub |
| Main camera | 12 MP RGB camera; FOV 109.6° diagonal |
| IMU | Main 6-DOF IMU |
| Audio | 3 microphones and 2 speakers |
| Storage | Onboard 64 GB eMMC |
| Wireless connectivity | Wi-Fi 6 (2.4 GHz only, no 5 GHz) and BLE 5.4 |
| Wired interfaces | USB Type-C |
| Expansion ports | Vision expansion port: MIPI CSI B for a second camera and IMU or custom modules. General expansion port: MIPI CSI B for ToF, SD card, or custom modules |
| Power | External power supply only (5V 3A), no internal battery |
| Physical buttons | 3 buttons on one side: 1 power/wake and 2 function keys (shutter/mode, volume); mappings are software-configurable |
| Indicators | Green status LED and white camera/privacy LED (lit while preview, photo, or recording is active) |
| Firmware ABI | rv64 + musl lp64d (`sun252iw1p1`), Tina V861 SDK overlay |

<img src="docs/public/images/main-unit-dimensions.png" alt="reGoggles main unit mechanical dimensions in millimetres" width="100%" />

*Main unit dimensions (mm)*

## 🧩 Expansion Modules

Every expansion module is **100% full-stack open source** (hardware and
software) with commercial-compliant usage rights for all scenarios. Modify an
existing module or start your own.

| Module | What it does | Hardware | Software | Status |
| --- | --- | --- | --- | --- |
| Vision Module | Adds a second camera and IMU for stereo video, depth sensing, and visual-inertial data capture | CERN-OHL-W-2.0 | Apache-2.0 | Hardware open source — Jan 2027 |
| General Module | Adds an SAMD21 MCU providing 8 GPIO, 4 ADC, and 4 PWM channels for external sensors and peripherals | CERN-OHL-W-2.0 | Apache-2.0 | Hardware open source — Jan 2027 |
| MIPI ToF module | Adds ToF depth sensing, pairing with the built-in camera (cam 0); it shares the external camera's MIPI path and cannot be used at the same time as cam 1 | CERN-OHL-W-2.0 | Apache-2.0 | Software supported — 0.1.0; hardware coming soon |

See [Expansion modules](docs/reference/hardware/expansion-modules.md) for
port details and the I/O API.

## 🧭 System overview

This repository (`regoggles`) is the reGoggles firmware overlay for the
Allwinner V861 Tina SDK. It contains the board configuration, kernel and
platform integration, OpenWrt services, media pipeline, web console, host SDK,
tests, and the build pipeline that combines this overlay with a pinned Tina
SDK to produce a complete rv64 firmware image.

### Highlights

- **One control plane.** HTTP, WebSocket, and Bluetooth expose the same
  object/method model. `POST /v1/call` is the control entry,
  `WebSocket /v1/events` carries state and progress, and REST endpoints handle
  files, logs, and firmware uploads.
- **Self-describing API.** Every device reports its capabilities, objects,
  methods, and parameter types through `api.manifest` (`regoggles.api`).
- **Synchronized capture sessions.** Combine video, audio, IMU, and ToF tracks
  into one session directory with a `session.json` manifest and monotonic
  timestamps on separate clock domains.
- **Focused device services.** A single gateway process fronts dedicated
  hardware services over ubus; media and control logic stay on-device while
  applications run outside it.
- **Host integration.** Use the Python clients over Wi-Fi/USB or Bluetooth,
  preview the ROS 2 bridge, or call it from an LLM agent through the preview
  MCP server.
- **Target platform.** Allwinner V861 (`sun252iw1p1`), Linux 6.6, rv64 +
  musl lp64d.

### Capabilities

| Area | Capabilities |
| --- | --- |
| Camera | Camera start/stop and configuration, dual-camera support, RTSP output, WebRTC browser preview, still photos, and session thumbnails |
| Audio | Audio capture to MP4 or WAV, playback, microphone selection, and volume control |
| IMU | Sampling, live streams, calibration, camera-frame synchronization, and `.rgimu` recording |
| ToF | Depth ranging and `.rgtof` recording on the expansion interface |
| Capture sessions | Video, audio, IMU, and ToF tracks in supported combinations, timestamped on separate clock domains, with a `session.json` manifest |
| Files | Session listing, resumable downloads, and packaged export |
| Device management | Wi-Fi client/AP, Bluetooth pairing, USB NCM networking with adb debugging, OTA updates with main-board A/B rollback, time, thermal and health monitoring, reboot, factory reset, accounts, and roles |
| Interfaces | HTTP/WebSocket API, transparent BLE pipe, built-in web console, Python SDK, and preview ROS 2 bridge and MCP integration |

> **Thermal protection — do not disable it.** reGoggles is fanless and worn on
> the head. The default thermal policy caps bitrate, stops streams, ends
> capture, and finally powers off at the upper threshold. Disabling it removes
> the user-space protection (the kernel's CPU clamp and critical power-off
> remain); raising its thresholds or forcing streams/capture to restart after
> a thermal stop delays or bypasses that protection and adds thermal risk, and
> can overheat the device. See [Diagnostics](docs/guides/diagnostics.md)
> and the [system API](docs/api/objects/system.md).

### Architecture

![reGoggles software architecture](docs/public/diagrams/system-architecture.svg)

`regogglesd` is the only network-facing service. It authenticates clients,
routes calls over ubus, forwards events, and owns capture-session orchestration
and the file library. Dedicated daemons own each hardware domain:

| Daemon | Role |
| --- | --- |
| `regogglesd` | Control gateway — HTTP/WebSocket, auth, event broker, capture orchestration, file library, BLE bridge |
| `sysd` | System, network (Wi-Fi/USB), power, thermal, LEDs, time, factory reset |
| `camerad` | Camera control — modes, streams, photos, hot-plug |
| `sensord` | IMU sampling, live streams, calibration, camera frame sync |
| `audiod` | Audio capture, playback, microphone selection, volume |
| `tofd` | ToF depth stream, samples, `.rgtof` recording |
| `otad` | A/B OTA and module firmware updates |
| `inputd` | Button focus stack and input injection |
| `iod` | Expansion I/O — GPIO/PWM/ADC and downstream I2C |
| `media-pipeline` | Native media process — VIN/ISP/VENC, recording, RTSP, WebRTC |

Each hardware domain has one owner. Other services request access through the
gateway, which keeps the device small enough for its rv64 target and makes each
capability independently observable. Media data stays in `media-pipeline`
instead of passing through the control API. The `webrtcd` package supplies
libpeer and a manual bench target; normal operation does not start a separate
WebRTC daemon, and the active WebRTC sink runs inside `media-pipeline`. A
companion chip (WQ7036AX) manages Bluetooth, buttons, audio codec, and power
control.

## 🗺️ Roadmap and Status

We continuously develop and validate the reGoggles firmware, SDKs, host
integrations, and open expansion modules. The current public build is an early
**alpha** for evaluation and development; timelines below are at month
precision.

| Item | Timeline | Description | Status | Documentation |
| :--- | :---: | :--- | :---: | :--- |
| Firmware, Control API & Consoles | Dec 2026 | Bench-validated rv64 build, HTTP/WS/BLE API, device management, A/B OTA, consoles, and module firmware. | ✅&nbsp;Done | [Build](docs/start/build-from-source.md) · [API](docs/api/index.md) |
| Dual-Camera & Synchronized Capture | Dec 2026 | Bench-validated dual-camera preview and capture; synced video, audio, IMU, and ToF sessions. | ✅&nbsp;Done | [Capture](docs/start/capture-sessions.md) · [Camera](docs/guides/camera.md) |
| MIPI ToF Module | Dec 2026 | Software support in 0.1.0; hardware coming soon. | ⏳&nbsp;Ongoing | |
| Python SDK & BLE Client | Dec 2026 | Preview; HTTP/WS/ubus and BLE clients, with tests, typed models, and packaging in progress. | ⏳&nbsp;Ongoing | |
| ROS 2 Bridge (Jazzy) | Dec 2026 | Preview; TF, calibration, dual-camera switching, and soak validation in progress. | ⏳&nbsp;Ongoing | |
| MCP Server | Dec 2026 | Preview; full tool coverage, role filtering, and agent examples in progress. | ⏳&nbsp;Ongoing | |
| Companion App SDK & Mobile App | Dec 2026 | Open-source Android/iOS SDK, reference app, and updated companion app. | ⏳&nbsp;Ongoing | |
| Vision & General Expansion Modules | Jan 2027 | Vision and General module hardware files open-sourced Jan 2027; stereo/depth and GPIO/ADC/PWM module SDKs and firmware ongoing. | ⏳&nbsp;Ongoing | |
| ToF Ranging & Multi-Zone Depth API | Feb 2027 | Distance/ROI measurement and multi-zone depth output. | ⏳&nbsp;Ongoing | |
| Video Stabilization (EIS) & Imaging/Audio Tuning | Feb 2027 | IMU-assisted EIS, camera tuning, and audio profiles. | ⏳&nbsp;Ongoing | |
| End-to-End Capture Sync Optimization | Feb 2027 | Lower capture latency and tighter A/V, dual-camera, ToF, and IMU sync. | ⏳&nbsp;Ongoing | |
| Getting Started Guide (Evaluation Model) | Feb 2027 | Setup guide and first capture walkthrough. | ⏳&nbsp;Ongoing | |
| API Freeze & Platform Soak Validation | Q1 2027 | API contract freeze, long-run validation, and unified release. | ⏳&nbsp;Ongoing | |
| Allwinner Tina SDK | Q1 2027 | Public SDK source, build guide, download, and checksums. | ⏳&nbsp;Ongoing | |

See [Roadmap](docs/project/roadmap.md) for the detailed roadmap.

## 🔌 Control and data interfaces

The device is intended for use on a trusted local network. The HTTP control
plane is plaintext; BLE control traffic is protected by the paired Bluetooth
link.

- **Control:** `POST /v1/call` with
  `{"object": "...", "method": "...", "args": {}}`.
- **Events:** `WebSocket /v1/events`, optionally filtered by event-name prefix
  such as `capture.*` or `camera.*`.
- **Files:** REST endpoints under `/v1/files/` for session browsing,
  resumable download, and export.
- **Bluetooth:** the BLE pipe carries the same `/v1/call` JSON envelope and can
  subscribe to events over `bt.events`; file transfer and firmware upload use
  Wi-Fi or USB.
- **Python:** `packages/regoggles` provides the HTTP/ubus client, and
  `sdk/python/regoggles_ble` provides the Bluetooth client. Examples are in
  `sdk/python/examples/`.
- **ROS 2:** `integrations/ros2/` contains a ROS 2 Jazzy bridge for camera,
  IMU, audio, capture control, and health monitoring.
- **MCP:** `integrations/mcp/` exposes the device to LLM and agent clients.
- **Web console:** open `http://<device>/` in a browser. Complete the first-run
  credential setup before using the API.

## 📚 Documentation

The public documentation is a VitePress site under `docs/`. Run it locally:

```bash
cd docs
npm install
npm run dev      # local preview
npm run build    # static build
```

Start with [docs/index.md](docs/index.md). The documentation version follows
the firmware version and is shown in the site navigation; released versions
are kept as immutable snapshots.

### Repository layout

| Path | Purpose |
| --- | --- |
| `packages/` | Device services, HTTP/BLE gateway, media pipeline, WebRTC service, web console, and the in-device `regoggles` client |
| `bsp/` | Kernel driver overlay, including the IMU driver |
| `device/`, `spl/`, `rtos/`, `mcu/` | Board, boot, RTOS, and module firmware configuration |
| `openwrt/` | OpenWrt target definitions, root filesystem, and package recipes |
| `patches/` | Text patches applied to the Tina SDK |
| `platform/` | SoC ISP and platform integration files |
| `sdk/python/` | Host-side Python BLE client and examples |
| `integrations/ros2/` | ROS 2 Jazzy bridge workspace |
| `integrations/mcp/` | MCP server for LLM/agent control |
| `firmware-bundle/` | Module firmware with a SHA-256 `MANIFEST`; PY32 and SAMD21 are built from `mcu/` when host toolchains are present, WQ is prebuilt |
| `scripts/` | Build, packaging, documentation, and validation helpers |
| `tests/`, `tools/` | On-device API tests and host-side tooling |
| `setup.sh`, `sdk-version.txt`, `GLOSSARY.md` | Overlay entry point, pinned SDK and vendor-patch contract, and project terminology |

`tina-sdk/` and `build/` are local, gitignored directories used for the
external SDK checkout.

### Build the firmware

#### Prerequisites

- A Linux host environment supported by the Tina V861 SDK.
- A repo-managed vendor checkout of the Tina V861 SDK, matching the release
  and manifest recorded in [sdk-version.txt](sdk-version.txt):
  - release: `ipc-v861-tina-v1.1-release`
  - branch: `product-ipc-v861-tina-stable`
  - manifest commit: `4d10fa0fd87d15df9f7a5bea0152c63e062c6004`
- The vendor patch bundles referenced by `sdk-version.txt`.
- Optional host toolchains for the in-tree module firmware:
  `arm-none-eabi-gcc` (PY32) and PlatformIO (SAMD21). When both are
  available, `./setup.sh build` compiles the firmware from `mcu/` and updates
  `firmware-bundle/`; otherwise the existing bundle is reused.

The Tina SDK and vendor patch bundles are supplied separately under the
vendor's terms and are not redistributed in this repository.

#### Prepare the SDK base

Place the vendor SDK checkout at `tina-sdk/tina-v861` and make it available to
the overlay:

```bash
mkdir -p tina-sdk build
ln -s ../tina-sdk/tina-v861 build/tina-v861
```

Place the vendor patch bundles in `tina-sdk/patches/`, then apply or verify
the vendor patch sets:

```bash
scripts/sdk-vendor-patches.sh --apply
scripts/sdk-vendor-patches.sh --check
```

If the SDK lives outside the repository, set
`REGS_SDK_DIR=/path/to/tina-sdk/tina-v861` and
`VENDOR_PATCH_DIR=/path/to/vendor/patches` instead. Keep the SDK checkout
unmodified by hand; keep repository-specific changes in `patches/` or this
repository.

The first `setup.sh` run records the vendor-patched HEAD of each SDK project
in `.regoggles-sdk-base.json`. Every later run restores the SDK to that base
before applying the overlay, so stale worktree changes cannot cause patch
drift.

#### Build

From the repository root:

```bash
./setup.sh build
```

`setup.sh` performs the following steps:

1. Builds the in-tree PY32 and SAMD21 firmware (and the SAMD21 production
   bootloader) when the host toolchains are available, updating
   `firmware-bundle/` and its `MANIFEST`. The WQ companion image is external
   and is left untouched.
2. Restores the SDK to the recorded vendor-patched base.
3. Overlays this repository onto the SDK and applies `patches/` strictly.
4. Regenerates the OpenWrt configuration and runs the
   `lunch v861-regoggles-tina` build.
5. Adds kernel modules and `firmware-bundle` to the root filesystem.
6. Packs the image and checks the artifact name and architecture.

Use `./setup.sh build --no-mcu` to reuse `firmware-bundle/` unchanged, or
`./setup.sh build --with-mcu` to require a source build of the module
firmware.

The resulting image is:

```text
build/tina-v861/out/v861/regoggles/openwrt/v881m3-wb2_linux_regoggles_uart0.img
```

If `REGS_SDK_DIR` is set, use `$REGS_SDK_DIR/out/v861/regoggles/openwrt/`
instead.

#### Verify the artifact

```bash
SDK_DIR="${REGS_SDK_DIR:-$PWD/build/tina-v861}"
grep 'LICHEE_ARCH' "$SDK_DIR/out/v861/regoggles/openwrt/.buildconfig"
readelf -h "$(find "$SDK_DIR/out/v861/regoggles" -type f -name vmlinux -print -quit)" | grep -E 'Class:|Machine:'
readelf -h "$(find "$SDK_DIR/out/v861/regoggles" -type f -name busybox -print -quit)" | grep -E 'Class:|Machine:'
readelf -l "$(find "$SDK_DIR/out/v861/regoggles" -type f -name busybox -print -quit)" | grep -i interpreter
```

Expected results: `LICHEE_ARCH=riscv64`, `ELF64` and `RISC-V` for both
binaries, and `/lib/ld-musl-riscv64.so.1` as the busybox interpreter. The
`LICHEE_ROOTFS` label in the SDK can contain a glibc-looking name; the
interpreter check is the actual libc proof.

To flash the image, see [Flash](docs/start/flash-and-first-boot.md); the CLI
flashing tool is OpenixCLI (`openixcli`), available for Linux, macOS, and
Windows.

### Bundled firmware

`firmware-bundle/` contains the module firmware required by the complete
image. PY32 and SAMD21 are built from in-tree sources under `mcu/` when the
host toolchains are available; the WQ companion image is an external vendor
binary. The build verifies every file against `firmware-bundle/MANIFEST`
before adding it to the root filesystem. Vendor redistribution terms for
these binaries must be respected when distributing the repository or release
images.

## 🙌 Acknowledgments and contributors

reGoggles would not exist without the support of Seeed Studio and the open
source community.

**Ecosystem and software:** Seeed Studio

**Hardware partners:** Allwinner

**Prototype contributors:** Seeed Studio AI Sensing Team

**Contributors:** coming soon — open a PR to be listed here.

## 📄 License

- **Expansion-module hardware design** © 2026 Seeed Studio Co., Ltd. — open
  sourced under [CERN-OHL-W-2.0](https://ohwr.org/cern_ohl_w_v2.txt).
- **Software and documentation** © 2026 Seeed Studio Co., Ltd. — open sourced
  under [Apache-2.0](LICENSE).

| Item | Expansion-module hardware (CERN-OHL-W-2.0) | Software and documentation (Apache-2.0) |
| --- | --- | --- |
| Commercial use | ✅ Allowed | ✅ Allowed |
| Modification | ✅ Allowed | ✅ Allowed |
| Redistribution | ✅ Allowed | ✅ Allowed |
| Closed-source integration | ❌ Conditional (see CERN-OHL-W-2.0) | ✅ Allowed (no disclosure required) |
| Copyright retention | ✅ Required | ✅ Required |
| License text retention | ✅ Required | ✅ Required |
| Modification notice | ✅ Required (date and description) | ✅ Required (description) |
| Patent grant | ✅ Explicit | ✅ Explicit |
| Source provision on distribution | ✅ Must provide complete source | ❌ Not required |
| Third-party compatible modules | ✅ Allowed; modules that only implement the published interface may stay closed | ✅ Allowed |

External build inputs and third-party components keep their own licenses:

- **Tina SDK (Allwinner):** not redistributed here. The SDK package carries the
  Allwinner copyright and "AS IS" disclaimer, which cover the SDK package,
  proprietary content, and prebuilt binaries; open-source components inside
  the SDK keep their own licenses and are not relicensed by it — Linux
  `GPL-2.0 WITH Linux-syscall-note` (upstream), OpenWrt `GPL-2.0-only`
  (upstream), U-Boot `GPL-2.0-or-later` (upstream, per-file exceptions),
  Allwinner BSP drivers, headers, and platform configs per-file SPDX
  (identifiers include `GPL-2.0-only`, `GPL-2.0`, `GPL-2.0-or-later`,
  `GPL-2.0 OR MIT`, `MIT`, `BSD-3-Clause`, and `ISC`; Allwinner's BSP also
  ships a `LICENSES/` directory), Allwinner build and tool code where shipped
  and marked as such in the SDK under its MIT-style license, and RTOS,
  prebuilt toolchains, and vendor binaries per the license or notice supplied
  with the actual SDK checkout.
- **Vendored libraries:** libpeer (MIT), cJSON / coreHTTP / coreMQTT (MIT),
  libsrtp / usrsctp (BSD-3-Clause), mbedtls (Apache-2.0 OR GPL-2.0-or-later),
  OpenPuya PY32 code (BSD-3-Clause), FlashStorage (LGPL-2.1).
- **Bundled firmware:** vendor terms apply; see
  [`firmware-bundle/`](docs/reference/hardware/firmware-bundle.md).

See [`docs/reference/third-party-notices.md`](docs/reference/third-party-notices.md)
and [`docs/project/license.md`](docs/project/license.md) for the full list.

> [!WARNING]
> **0.1.0 is an early alpha release.** It has been built and bench-validated
> only for evaluation and development, and has not been fully tested across
> all hardware, module, and long-running scenarios. APIs, session formats, and
> firmware behaviour may change between releases, and preview integrations
> (ROS 2 bridge, MCP server) are not yet validated for production use. It is
> not intended for production, safety-critical, or unattended operation — back
> up captured data, keep the thermal policy enabled, and use it at your own
> risk.

## ☎️ Contact us

- **Open source progress and technical support:** Ray — lei.he@seeed.cc
- **Partnerships and customization:** Alfred — ting.lei@seeed.cc
