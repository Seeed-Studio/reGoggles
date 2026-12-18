---
layout: home
title: reGoggles
titleTemplate: false

hero:
  name: reGoggles
  text: Open Smart Goggles for Industrial AI Assistance
  tagline: Open source, expandable, industrial AI, ego-data capture. One self-describing API for cameras, microphones, IMUs, and ToF, with a complete firmware build from source.
  image:
    src: /images/regoggles-hero.png
    alt: reGoggles smart goggles
  actions:
    - theme: brand
      text: Get started
      link: /start/overview
    - theme: alt
      text: Build the firmware
      link: /start/build-from-source
    - theme: alt
      text: Roadmap
      link: /project/roadmap

features:
  - title: Goggle form factor
    details: Built for industrial environments, with hands-free audio control, local 64 GB storage, 2.4 GHz Wi-Fi 6, and BLE 5.4.
  - title: Modular expansion
    details: Two expansion ports add cameras, depth sensing, and GPIO/ADC/PWM — every official module is full-stack open source.
  - title: Synchronized data
    details: Video, audio, IMU, and ToF land in one session directory with a session.json manifest, timestamped on separate monotonic clock domains.
  - title: Open SDK and firmware
    details: Reproducible rv64 firmware build, Python and BLE clients, and preview ROS 2 and MCP integrations — no lock-in.
---

::: warning 0.1.0 is an alpha release
This is an early alpha build for evaluation and development. It has not been
fully tested across all hardware, module, and long-running scenarios; APIs
and session formats may change between releases, and the preview integrations
(ROS 2 bridge, MCP server) are not yet validated for production use. It is not
intended for production, safety-critical, or unattended operation — back up
captured data and keep the thermal policy enabled.
:::

## Product

<div class="module-images">
  <figure>
    <img src="./public/images/main-unit.png" alt="reGoggles main unit" />
    <figcaption>Main unit — V881M3-WB2 + WQ7036AX, 12 MP camera, 6-DOF IMU, three microphones, 64 GB eMMC, 2.4 GHz Wi-Fi 6 and BLE 5.4.</figcaption>
  </figure>
</div>

<div class="module-images">
  <figure>
    <img src="./public/images/expansion-modules.jpg" alt="General and Vision expansion modules" />
    <figcaption>Expansion modules — General (SAMD21: 8 GPIO, 4 ADC, 4 PWM) and Vision (second camera + IMU).</figcaption>
  </figure>
</div>

## How it works

| Layer | What it does |
| --- | --- |
| Sensors | Built-in camera and IMU, expansion camera and IMU, three microphones, ToF and expansion I/O, all timestamped on the session's monotonic clocks |
| Device services | One network-facing gateway (`regogglesd`) over ubus; each hardware block has one owner |
| Interfaces | HTTP `/v1/call`, WebSocket `/v1/events`, the BLE pipe, RTSP preview, and REST file endpoints |
| Clients | Web console, Python SDK, BLE client, ROS 2 bridge (preview), and MCP server (preview) |

## Architecture

<Diagram
  src="/diagrams/system-architecture.svg"
  alt="reGoggles system architecture showing clients, the regogglesd gateway, ubus services, the media data plane, hardware, and the companion chip"
  caption="The gateway handles authentication, routing, and orchestration. Sensor and media data are written or streamed by native services without passing through the control API."
/>

## Start

| Task | Start here |
| --- | --- |
| Understand what the device is and how it works | [Overview](/start/overview) |
| Connect and make your first API call | [Quick start](/start/quick-start) |
| Record or stream sensor data | [Guides](/guides/) |
| Build a client or connect an existing system | [API](/api/) and [Integrations](/integrations/) |
| Build or modify the firmware | [Development](/development/) |
| Look up a file format, protocol, or hardware detail | [Reference](/reference/) |

## Docs

**Start** introduces the device, hardware, first connection, and build flow.
**Guides** walk through common tasks: capture, camera, audio, IMU, ToF, files,
network, updates, and diagnostics. **API** documents the call model and every
`regoggles.*` object. **Development** covers the internal architecture, SDK
overlay, build, and test workflow. **Integrations** shows the Python and BLE
clients, the ROS 2 bridge (preview), and the MCP server (preview).
**Reference** keeps the formats, hardware notes,
versioning rules, and glossary.

Project information:
[Roadmap](/project/roadmap) · [License](/project/license) ·
[Security](/project/security) ·
[Releases](/project/release-notes) · [Community](/project/community) ·
[FAQ](/project/faq)
