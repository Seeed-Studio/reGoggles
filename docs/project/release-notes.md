# Releases

## 0.1.0 — Alpha (2026-12-20)

0.1.0 is the first public **alpha** firmware release. It is intended for
evaluation and development only and has not been fully tested across all
hardware, expansion modules, and long-running scenarios. APIs, session
formats, and firmware behaviour may change between releases; preview
integrations (ROS 2 bridge, MCP server) are not yet validated for production
use.

Do not use this release for production, safety-critical, or unattended
operation. Back up captured data and keep the thermal policy enabled.

## Baseline

This documentation set corresponds to firmware baseline `0.1.0` (read from
`REGOOGLES_VERSION`). The baseline covers:

- the object/method API over HTTP, WebSocket, and BLE;
- synchronized capture of video, audio, IMU, and ToF tracks;
- camera streaming, photo capture, storage, OTA, and device management;
- Python and BLE clients, plus the ROS 2 bridge (preview);
- the pinned Tina SDK overlay and reproducible firmware build.

## Policy

- Firmware releases follow the `vMAJOR.MINOR.PATCH` scheme and include a UTC
  build stamp.
- Documentation versions follow firmware releases; released snapshots stay
  immutable.
- API compatibility is reported separately through `api_version` in
  `api.manifest`.

Ongoing work and planned items are listed in [Roadmap](/project/roadmap). Release rules
are in [Versioning](/reference/versioning) and
[Docs versions](/development/documentation-versioning).
