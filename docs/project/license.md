# License

## Project licenses

Project-owned source code, overlay files, build scripts, and documentation in
this repository are licensed under the Apache License, Version 2.0 (SPDX:
`Apache-2.0`). The full license text is in the repository's root `LICENSE`
file.

Apache 2.0 permits use, modification, and redistribution, including commercial
use, and includes an express patent grant. Redistributions must keep the
license and required notices and identify significant changes to modified
files. The software is provided without warranties or conditions of any kind.

Expansion-module hardware design files are licensed under the CERN Open
Hardware License — Weakly Reciprocal, Version 2.0 (SPDX: `CERN-OHL-W-2.0`),
published at <https://ohwr.org/cern_ohl_w_v2.txt>.

| | Expansion-module hardware (CERN-OHL-W-2.0) | Software and documentation (Apache-2.0) |
| --- | --- | --- |
| Commercial use | Allowed | Allowed |
| Modification | Allowed | Allowed |
| Redistribution | Allowed | Allowed |
| Closed-source integration | Conditional (see CERN-OHL-W-2.0) | Allowed (no disclosure required) |
| Copyright retention | Required | Required |
| License text retention | Required | Required |
| Modification notice | Required (date and description) | Required (description) |
| Patent grant | Explicit | Explicit |
| Source provision on distribution | Must provide complete source | Not required |
| Third-party compatible modules | Allowed; modules that only implement the published interface may stay closed | Allowed |

## External Tina SDK

The firmware is an overlay on the Allwinner Tina V861 SDK. The SDK is not
redistributed in this repository; it is fetched separately and pinned by
`sdk-version.txt` (`ipc-v861-tina-v1.1-release`,
`SDK_MANIFEST_COMMIT=4d10fa0fd87d15df9f7a5bea0152c63e062c6004`).

The SDK carries the Allwinner Technology Co., Ltd. copyright and disclaimer
(`build/disclaimer/Allwinnertech_Disclaimer_Notice.txt` and the SDK README):

- Allwinner is a trademark of Allwinner Technology Co., Ltd.;
- the SDK is provided "AS IS", without warranties of title, non-infringement,
  accuracy, performance, or fitness;
- third-party licences may be required to implement a product — the notice
  names codecs and standards such as Sony, DTS, Dolby, AVS, and MPEG LA — and
  the integrator is responsible for obtaining them.

These are supplier terms for the SDK package as distributed by Allwinner,
covering its proprietary content and prebuilt binaries. They do not relicense
the open-source components included in the SDK, each of which keeps its own
license as listed below.

### Open-source components in the SDK

| SDK component | License |
| --- | --- |
| Linux kernel (`kernel/linux-6.6-xuantie`) | `GPL-2.0 WITH Linux-syscall-note` (upstream) |
| OpenWrt (`openwrt/openwrt`) | `GPL-2.0-only` (upstream) |
| U-Boot (`brandy/brandy-2.0/u-boot-2023`) | `GPL-2.0-or-later` (upstream; per-file exceptions apply) |
| Allwinner BSP drivers, headers, and platform configs (`bsp/`) | Per-file SPDX headers; identifiers include `GPL-2.0-only`, `GPL-2.0`, `GPL-2.0-or-later`, `GPL-2.0 OR MIT`, `MIT`, `BSD-3-Clause`, and `ISC`. Allwinner's BSP also ships a `LICENSES/` directory (`GPL-2.0.txt`, `MIT.txt`, `BSD-3-Clause.txt`, `ISC.txt`, each carrying the Allwinner copyright). Some third-party driver files carry no SPDX header; confirm those individually. |
| Allwinner build and tool code (where shipped with the SDK and marked as such) | Allwinner MIT-style license: `LICENSES/MIT.txt`, standard MIT text with `Copyright (C) 2020-2026 Allwinner Technology Co., Ltd.` |
| Allwinner RTOS (`rtos/lichee/rtos`), prebuilt toolchain, vendor binaries, and other proprietary content | Per the license and notice supplied with the actual SDK checkout; not determined by this repository |

For the SDK actually built against, the license files and per-file headers in
the locked SDK checkout govern.

Building and distributing an image therefore means complying with both the
Allwinner SDK supplier terms and the license of every SDK component included in
the image. See [Notices](/reference/third-party-notices) for the full list.

## Third-party components in this repository

Vendored libraries and firmware keep their own license files next to their
sources. The main ones are listed in
[Notices](/reference/third-party-notices): the WebRTC peer library and its
dependencies, the MCU vendor code, and the module firmware under
`firmware-bundle/`.

When redistributing source or firmware images, preserve the applicable license
files and copyright notices in their original directories. The project-level
license does not override the terms of third-party or vendor components.
