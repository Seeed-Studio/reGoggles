# Services

Only `regogglesd` listens on the network. It converts HTTP, WebSocket, and BLE
requests into ubus calls and forwards events back to clients. Hardware access
is divided by subsystem, so each service has a narrow responsibility and a
clear API surface.

## Responsibilities

| Service or package | Main responsibility | API objects |
| --- | --- | --- |
| `regogglesd` | HTTP/WebSocket gateway, authentication routing, capture orchestration, file library, log access, BLE bridge | `regoggles.capture`, `regoggles.files`, `regoggles.log`, `regoggles.api` |
| `sysd` | System state, thermal policy, time, LEDs, USB, Wi-Fi, accounts, pairing, discovery, expansion-slot power | `regoggles.system`, `regoggles.network.wifi`, `regoggles.auth`, `regoggles.bt`, `regoggles.discovery` |
| `camerad` | Camera sessions, stream lifecycle, recording session control, media-process supervision | `regoggles.camera` |
| `sensord` | IMU sampling, live streams, calibration, recording, frame sync | `regoggles.sensor` |
| `audiod` | Audio-only capture, playback, microphone and volume control | `regoggles.audio` |
| `tofd` | ToF streaming, frames, orientation, recording | `regoggles.tof` |
| `otad` | Main-board and module firmware updates | `regoggles.ota` |
| `inputd` | Input focus, key events, keymap | `regoggles.input` |
| `iod` | Expansion-board GPIO, PWM, ADC, I2C, and sensor access | `regoggles.io` |
| `media-pipeline` | Camera capture, encoding, recording, RTSP, and in-process WebRTC | No public API object |

The `webrtcd` package provides libpeer and a manual bench target. The active
WebRTC sink runs inside `media-pipeline`, so normal operation does not require
a separate WebRTC daemon.

## Calls

Internal services communicate over ubus. The gateway handles cross-service
orchestration, most visibly in `regoggles.capture`. A service that owns a
hardware resource performs all direct access to it. Services publish state
changes as events, and the gateway forwards those events to subscribers.

`media-pipeline` is not registered on ubus. `camerad` starts and supervises it
and passes runtime capture commands outside the bus. Recording data stays
inside the media and sensor services; the gateway coordinates start and stop
and owns the session manifest.

<Diagram
  src="/diagrams/call-path.svg"
  alt="Control call and event flow diagram showing authentication and validation in regogglesd, invocation through ubus, synchronous replies, and asynchronous state events"
  caption="The gateway is the single validation and routing point. Services retain ownership of their state and publish complete snapshots as events."
/>

For resource rules, see [Concurrency](/development/concurrency-and-ownership).
The public contract is documented under [API](/api/).
