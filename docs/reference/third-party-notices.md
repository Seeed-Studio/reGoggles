# Notices

This page lists the licenses and notices that apply to components shipped
with, or required to build, reGoggles. The project itself is licensed under
Apache-2.0; expansion-module hardware designs are under CERN-OHL-W-2.0. See
[License](/project/license) for the full terms.

## In this repository

### WebRTC peer library (`packages/webrtcd/libpeer`)

The vendored `libpeer` library is MIT-licensed (Copyright (c) 2021 sepfy);
see `packages/webrtcd/libpeer/LICENSE`. Its dependencies under
`packages/webrtcd/libpeer/third_party/` keep their own licenses:

| Component | License |
| --- | --- |
| cJSON | MIT |
| coreHTTP | MIT |
| coreMQTT | MIT |
| libsrtp | BSD-3-Clause |
| usrsctp | BSD-3-Clause |
| mbedtls | Apache-2.0 OR GPL-2.0-or-later (dual) |

Each directory contains its own `LICENSE` file with the full text.

### MCU firmware sources (`mcu/`)

| Component | License |
| --- | --- |
| PY32 vendor code (`mcu/py32-i2c-proxy/vendor/`) | BSD-3-Clause (OpenPuya) |
| PY32 device family pack (`Puya.PY32F0xx_DFP.1.2.6.pack`) | Puya vendor terms |
| SAMD21 `FlashStorage` (`mcu/samd21-bridge/lib/FlashStorage/`) | LGPL-2.1 (Arduino LLC) |
| SAMD21 `nvstore`, bridge sources | Project code, Apache-2.0 |

### Bundled firmware (`firmware-bundle/`)

`firmware-bundle/` carries the module firmware shipped in the image. PY32 and
SAMD21 are built from the sources under `mcu/`; the WQ companion image is
provided by the vendor. Redistribution and use of these binaries are governed
by the vendor terms; confirm them before publishing release images. See
[Bundle](/reference/hardware/firmware-bundle).

### Other vendored directories

Any directory containing a `LICENSE`, `LICENSE.txt`, `COPYING`, or vendor
notice keeps that license for its contents; the project-level license does not
override it.

## Required to build: the Tina SDK

The complete image is built by overlaying this repository on the Allwinner
Tina V861 SDK. The SDK is not redistributed here; it is supplied separately
and pinned by `sdk-version.txt` (`ipc-v861-tina-v1.1-release`,
`SDK_MANIFEST_COMMIT=4d10fa0fd87d15df9f7a5bea0152c63e062c6004`).

The SDK README and `build/disclaimer/Allwinnertech_Disclaimer_Notice.txt`
carry the Allwinner Technology Co., Ltd. copyright and disclaimer:

- Allwinner is a trademark of Allwinner Technology Co., Ltd., registered in
  the People's Republic of China and other countries;
- the SDK is provided "AS IS", without express or implied warranties;
- third-party licences may be required to implement a product (the notice
  names Sony, DTS, Dolby, AVS, and MPEG LA as examples), and the integrator
  is solely responsible for obtaining them.

These are supplier terms for the SDK package, its proprietary content, and
prebuilt binaries. They do not relicense the open-source components inside the
SDK, which keep their own licenses:

| SDK component | License |
| --- | --- |
| Linux kernel (`kernel/linux-6.6-xuantie`) | `GPL-2.0 WITH Linux-syscall-note` (upstream) |
| OpenWrt (`openwrt/openwrt`) | `GPL-2.0-only` (upstream) |
| U-Boot (`brandy/brandy-2.0/u-boot-2023`) | `GPL-2.0-or-later` (upstream; per-file exceptions apply) |
| Allwinner BSP drivers, headers, and platform configs (`bsp/`) | Per-file SPDX headers; identifiers include `GPL-2.0-only`, `GPL-2.0`, `GPL-2.0-or-later`, `GPL-2.0 OR MIT`, `MIT`, `BSD-3-Clause`, and `ISC`. Allwinner's BSP also ships a `LICENSES/` directory (`GPL-2.0.txt`, `MIT.txt`, `BSD-3-Clause.txt`, `ISC.txt`, each carrying the Allwinner copyright). Some third-party driver files carry no SPDX header; confirm those individually. |
| Allwinner build and tool code (where shipped with the SDK and marked as such) | Allwinner MIT-style license: `LICENSES/MIT.txt`, standard MIT text with `Copyright (C) 2020-2026 Allwinner Technology Co., Ltd.` |
| Allwinner RTOS (`rtos/lichee/rtos`), prebuilt toolchain, vendor binaries, and other proprietary content | Per the license and notice supplied with the actual SDK checkout; not determined by this repository |

For the SDK actually built against, the license files and per-file headers in
the locked SDK checkout govern. See
[License](/project/license#external-tina-sdk) for details.

## Distribution checklist

- Keep the Apache-2.0 `LICENSE` for project code and documentation, and keep
  the CERN-OHL-W-2.0 notice for expansion-module hardware files.
- Keep the `LICENSE` files and copyright notices in every third-party and
  vendor directory that is redistributed.
- When distributing a firmware image, include the GPL-2.0 source and notices
  for the Linux kernel, OpenWrt, and U-Boot components it contains, follow the
  per-file SPDX license of each Allwinner BSP file used, and observe the
  Allwinner SDK supplier terms for proprietary SDK content and prebuilt
  binaries.
- Confirm codec and standard patent licenses (for example H.264/H.265) for
  your distribution territory and use case.
- Confirm the redistribution terms for the vendor firmware in
  `firmware-bundle/`.
