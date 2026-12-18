# Overview

**Open Smart Goggles for Industrial AI Assistance**

*Open Source · Expandable · Industrial AI · Ego-Data Capture*

::: warning Alpha firmware (0.1.0)
The 0.1.0 firmware is an early alpha release for evaluation and development.
It has not been fully tested, APIs and formats may change, and preview
integrations (ROS 2 bridge, MCP server) are not yet validated for production
use. It is not intended for production, safety-critical, or unattended
operation.
:::

<img src="/images/regoggles-hero.png" alt="reGoggles smart goggles" class="hero-image" />

reGoggles is a starting point, not a finished product. It is an open platform
for wearable AI: an industrial smart-goggles form factor that exposes
cameras, microphones, IMUs, and expansion ports through one control API,
with application logic running off-device. Write an app, design a module, or
build your own wearable from the ground up.

## Features

- **Goggle form factor** — built for industrial environments.
- **Modular expansion** — two expansion ports for cameras, depth, and I/O.
- **Synchronized data** — video, audio, IMU, and ToF in one session on separate monotonic clock domains.
- **Dual-chip architecture** — Allwinner V881M3-WB2 for vision and Wuqi
  WQ7036AX for always-on audio and power management.
- **Hands-free interaction** — audio control keeps your hands on the work.
- **Universal connectivity** — 2.4 GHz Wi-Fi and Bluetooth Low Energy.
- **Local storage** — 64 GB onboard eMMC for extended recording.
- **Open SDK and firmware** — no lock-in ecosystem.

## What you can build

- **Industrial AI assistance.** Stream what the wearer sees and hears to an
  edge or cloud agent; keep the goggle light and run the intelligence
  off-device.
- **Ego-data capture.** Record synchronized video, audio, IMU, and depth into
  one session for training, analysis, or replay.
- **Robotics and embodied AI.** Bridge the device into ROS 2 or call it from
  an LLM agent through MCP.

## What is open

- **Main unit — software-open.** Firmware, SDK, and apps are fully open
  source. The mechanical drawings and exposed interfaces are published; the
  BOM and PCB stay closed.
- **Expansion modules — fully open.** Hardware and software alike: read the
  code, design a module, and add the features you need.

See [Expansion modules](/reference/hardware/expansion-modules) and
[Community](/project/community).

The firmware is an overlay on a pinned Tina SDK. The SDK remains outside this
repository, which contains the board integration, kernel patches, device
services, media pipeline, web console, host clients, tests, and build scripts
needed to produce a complete reGoggles image.

<div class="module-images">
  <figure>
    <img src="/images/main-unit.png" alt="reGoggles main unit" />
    <figcaption>Main unit — dual-chip V881M3-WB2 + WQ7036AX, 12 MP camera, 6-DOF IMU, three microphones, 64 GB eMMC.</figcaption>
  </figure>
  <figure>
    <img src="/images/vision-expansion-module.png" alt="Vision expansion module" />
    <figcaption>Vision expansion module — second camera and IMU for stereo and depth-ready capture.</figcaption>
  </figure>
</div>

## Capabilities

The same API is available over HTTP, WebSocket, and Bluetooth. It provides:

- RTSP and WebRTC camera previews, plus synchronized video, audio, IMU, and
  ToF capture;
- saved-session browsing, resumable downloads, session export, and storage
  management;
- Wi-Fi, Bluetooth pairing, accounts, time, thermal policy, and OTA updates;
- a built-in web console, Python and BLE clients, and preview ROS 2 and MCP
  integrations.

## Architecture

<Diagram
  src="/diagrams/platform-layers.svg"
  alt="Platform layers diagram: clients, interfaces, device services on ubus, Linux kernel and drivers, and the two-chip hardware with sensors"
  caption="Clients reach one device API. Device services own the hardware and keep media data off the control path."
/>

<Diagram
  src="/diagrams/system-architecture.svg"
  alt="System architecture diagram showing clients connecting to regogglesd, which controls hardware services over ubus while media-pipeline writes and streams data without passing through the gateway"
  caption="The gateway handles authentication, routing, and orchestration. Sensor and media data remain in native services and do not pass through the control API."
/>

Only `regogglesd` listens on the network. It authenticates each call, sends it
to the service that owns that hardware, and forwards events back to clients.
Camera frames, audio samples, and recordings take a separate path. They
remain inside the native media services and are written to storage or streamed
directly.

## Rules

The device describes itself through `api.manifest`, so a client can discover
what the current firmware supports instead of hard-coding a method list. All
tracks land in one session on the device's monotonic clocks (`CLOCK_BOOTTIME`
for video, audio, and IMU; `CLOCK_MONOTONIC` for ToF), with a wall-clock anchor
stored in every session. Each hardware resource has one owning service; other components
request access through that service. Long-running operations return an
accepted response and finish through events, keeping the control path
responsive.

## Platform

The supported target is the **regoggles** board on Allwinner V861
(`sun252iw1p1`), running Linux 6.6 with the rv64 + musl lp64d ABI. The
firmware overlay matches the Tina SDK release recorded in `sdk-version.txt`.

If you are new to the device, start with [Quick start](/start/quick-start).
For the interface model, read [Control](/start/control-model) and
[Capture](/start/capture-sessions). Hardware details are under
[Hardware](/start/hardware) and
[Expansion modules](/reference/hardware/expansion-modules). Firmware work begins with
[Architecture](/development/architecture) and
[SDK overlay](/development/tina-sdk-overlay).
