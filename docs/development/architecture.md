# Architecture

reGoggles separates control from media. One gateway handles clients and
coordination, a small set of daemons owns the hardware, and a native media
process handles capture, encoding, and streaming. This split keeps the control
API responsive under load and allows a failed media pipeline to recover without
restarting the gateway.

<Diagram
  src="/diagrams/system-architecture.svg"
  alt="Detailed system architecture diagram showing clients, regogglesd, the ubus service layer, media-pipeline, hardware, and the companion chip"
  caption="Control calls enter through regogglesd and travel over ubus. camerad supervises media-pipeline, which writes and streams data without routing it through the gateway."
/>

## Components

| Component | Responsibility |
| --- | --- |
| Linux host | Runs the services, media pipeline, and device API on the rv64 SoC |
| Companion chip | Bluetooth, buttons, audio codec, and power control |
| `regogglesd` | The only network-facing gateway; routes calls, forwards events, owns capture orchestration and the file library |
| Hardware daemons | `sysd`, `camerad`, `sensord`, `audiod`, `tofd`, `otad`, `inputd`, and `iod` |
| `camerad` | Camera sessions, stream lifecycle, and supervision of the media process |
| `media-pipeline` | Native child process for camera capture, encoding, recording, RTSP, and in-process WebRTC |
| Web console | Static browser UI served by the device |

The `webrtcd` package supplies libpeer and a manual bench target. Normal
operation does not start a separate WebRTC daemon; the active sink runs inside
`media-pipeline`.

## Hardware

<Diagram
  src="/diagrams/hardware-ownership.svg"
  alt="Hardware ownership diagram showing the V861 devices and companion chip functions mapped to the services that directly access them"
  caption="The direct owner is also the concurrency boundary. Other services request access through that owner rather than opening the hardware themselves."
/>

## Rules

1. **One call model.** HTTP, WebSocket, and Bluetooth use the same call
   envelope, object names, and method names.
2. **One owner per resource.** A camera, IMU, audio path, or firmware slot is
   controlled by one service. Other components request operations from it.
3. **State is explicit.** Stateful objects provide a status method and emit a
   complete state event when the state changes.
4. **Long work is asynchronous.** Operations that may take seconds return an
   accepted response and report progress through events.
5. **Media stays off the control bus.** Capture, encoding, recording, and
   streaming run in native services. The gateway coordinates sessions but does
   not relay data.
6. **Applications run elsewhere.** Clients, SDKs, ROS 2 nodes, and AI agents
   consume the device through its published interfaces.

For implementation details, see [Services](/development/services-and-ipc),
[Concurrency](/development/concurrency-and-ownership), and
[Media](/development/media-pipeline).
