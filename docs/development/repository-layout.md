# Repository

This repository contains the reGoggles overlay. The Tina SDK itself is an
external, pinned dependency; overlay files and patches are applied to a clean
SDK checkout.

| Path | Contents |
| --- | --- |
| `packages/` | Product services, HTTP/BLE gateway, media pipeline, WebRTC peer library, web console, and the in-device client library |
| `bsp/` | Kernel driver overlay |
| `device/` | Board configuration, device tree, and kernel configuration fragments |
| `openwrt/` | OpenWrt target, root filesystem overlay, and package recipes |
| `patches/` | Text patches applied to the Tina SDK |
| `spl/` | SPL configuration |
| `rtos/` | RTOS board and project configuration |
| `mcu/` | MCU firmware sources for camera-module and expansion bridges |
| `platform/` | SoC ISP and platform integration files |
| `sdk/python/` | Host-side Python BLE client and examples |
| `integrations/ros2/` | ROS 2 bridge workspace |
| `firmware-bundle/` | Module firmware with a SHA-256 `MANIFEST`; PY32 and SAMD21 build from `mcu/` when toolchains are present, WQ is prebuilt |
| `scripts/` | Build, packaging, documentation, and gate helpers |
| `tests/` | On-device API and stress tests |
| `tools/` | Host-side debugging, bench, and file-format utilities |
| `docs/` | Public documentation source for the VitePress site |
| `setup.sh` | Overlay and build entry point |
| `sdk-version.txt` | Pinned Tina SDK and vendor patch contract |
| `GLOSSARY.md` | Project terminology |

`tina-sdk/`, `build/`, `out/`, `.regoggles-state/`, and local configuration
directories are ignored and are not part of the repository. The Tina SDK is a
pinned external dependency; see
[SDK overlay](/development/tina-sdk-overlay).
