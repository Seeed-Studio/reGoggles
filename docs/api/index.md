# API

The device uses a small set of transports:

| Purpose | Transport |
| --- | --- |
| Control calls | `POST /v1/call` |
| Events and progress | `WebSocket /v1/events` |
| File download and export | REST endpoints under `/v1/files/` |
| Firmware upload | REST upload endpoint `/v1/ota/upload` |
| Logs and support bundle | Log methods and `/v1/log/bundle` |
| Bluetooth hosts | BLE transparent pipe carrying the same call envelope |

All control methods use the same object/method model. `api.manifest` on
`regoggles.api` returns the current device contract, including objects,
methods, parameters, and transports.

## Typical flow

1. Call `auth.login` and keep the returned bearer token.
2. Fetch `api.manifest` to discover the current objects and methods.
3. Send control calls to `POST /v1/call`.
4. Subscribe to `WebSocket /v1/events` for state snapshots and completion.
5. Use REST endpoints for file bytes and firmware uploads.

## Conventions

- [Conventions](/api/conventions) — call envelopes, accepted work,
  events, status snapshots, and versioning.
- [Auth](/api/authentication) — login, bearer tokens, roles, and
  Bluetooth behavior.
- [Errors](/api/errors) — error responses and HTTP status codes.
- [Events](/api/events) — WebSocket event streams and common event families.
- [BLE](/api/ble-protocol) — the Bluetooth transparent pipe.

## Objects

| Object | Purpose |
| --- | --- |
| [regoggles.system](/api/objects/system) | Device information, health, thermal policy, time, LEDs, USB, reboot, reset |
| [regoggles.auth](/api/objects/auth) | Login, tokens, passwords, SSH keys |
| [regoggles.network.wifi](/api/objects/network-wifi) | Wi-Fi station, hotspot, scanning, radio control |
| [regoggles.camera](/api/objects/camera) | Camera discovery, RTSP/WebRTC streams, photos, orientation |
| [regoggles.capture](/api/objects/capture) | Capture session orchestration and status |
| [regoggles.audio](/api/objects/audio) | Audio recording, playback, microphone settings, volume |
| [regoggles.sensor](/api/objects/sensor) | IMU sampling, live streams, recording, calibration, sync |
| [regoggles.tof](/api/objects/tof) | ToF depth streaming, frames, orientation, recording |
| [regoggles.files](/api/objects/files) | Session listing, storage, download/export support, deletion |
| [regoggles.ota](/api/objects/ota) | Main-board and module firmware updates, rollback |
| [regoggles.bt](/api/objects/bt) | Bluetooth pairing, name, advertising, events |
| [regoggles.input](/api/objects/input) | Input focus, events, and keymap |
| [regoggles.io](/api/objects/io) | Expansion-board GPIO, PWM, ADC, I2C, and sensor access |
| [regoggles.discovery](/api/objects/discovery) | Device discovery ledger |
| [regoggles.log](/api/objects/log) | Device log listing and tailing |
| [regoggles.api](/api/objects/api) | Capability and method discovery (`api.manifest`) |
