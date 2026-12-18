# Roadmap

We continuously develop and validate the reGoggles firmware, SDKs, host
integrations, and open expansion modules. The current public build is an early
**alpha** for evaluation and development; timelines below are at month
precision.

::: warning 0.1.0 is an alpha release
The current public release is an early **alpha** for evaluation and
development. It has not been fully tested across all hardware, modules, and
long-running scenarios; APIs and formats may change; and preview integrations
are still being validated. Do not use it for production, safety-critical, or
unattended operation.
:::

| Item | Timeline | Description | Status | Documentation |
| :--- | :---: | :--- | :---: | :--- |
| Firmware, Control API & Consoles | Dec 2026 | Bench-validated rv64 build, HTTP/WS/BLE API, device management, A/B OTA, consoles, and module firmware. | ✅&nbsp;Done | [Build](/start/build-from-source) · [API](/api/) |
| Dual-Camera & Synchronized Capture | Dec 2026 | Bench-validated dual-camera preview and capture; synced video, audio, IMU, and ToF sessions. | ✅&nbsp;Done | [Capture](/start/capture-sessions) · [Camera](/guides/camera) |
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

See [Releases](/project/release-notes) for released firmware and
[Versioning](/reference/versioning) for the compatibility model.