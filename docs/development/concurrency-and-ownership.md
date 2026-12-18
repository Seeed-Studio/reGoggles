# Concurrency

Two components should never open the same camera, audio device, IMU, or
firmware slot at the same time. Instead, one service owns each resource and
every other component requests operations from that service. This keeps
exclusion local to the owner and avoids shared locks between processes.

## Ownership

The main exclusive resources have the following owners:

| Resource | Owner |
| --- | --- |
| Capture session | `regogglesd` capture orchestrator |
| Video recording session | `camerad` |
| Camera pipeline and media process | `camerad` / `media-pipeline` |
| IMU sampling and live leases | `sensord` |
| Audio capture and playback | `audiod` or the active media session, coordinated by `regoggles.capture` |
| ToF stream | `tofd` |
| Firmware installation | `otad` |
| System clock and thermal policy | `sysd` |
| Capture-session state and file library | `regogglesd` |
| Expansion-slot power | `sysd`, through the companion chip |

Other components request operations from the owner instead of accessing the
hardware directly.

<Diagram
  src="/diagrams/resource-ownership.svg"
  alt="Table-like diagram mapping exclusive resources, including capture, audio, IMU, ToF, Wi-Fi, OTA, and input focus, to their authoritative service owners"
  caption="Exclusion belongs to the resource owner. A conflicting request is rejected with HTTP 409 E_STATE."
/>

## Paths

Daemons use event-driven control loops. Work that may block, such as network
association, storage updates, bus transactions, or firmware writes, is split
into state machines or background work so status requests and events remain
responsive.

A call that can finish quickly returns its result directly. A long operation
returns an accepted response immediately and reports completion through
events. Clients therefore do not need to hold a connection open while hardware
work continues.

## State

Stateful objects keep one authoritative status. A state change emits a
complete `X.state` event, so clients do not need to poll or reconstruct
partial updates. After reconnecting, a client reads the current status once
and continues from events.

## Isolation

Camera and media pipelines run in a dedicated process, so a media failure can
be recovered without restarting the control gateway. Capture sessions are
coordinated across services, while the sensor-to-file path remains inside the
media and sensor services.

For related details, see [Services](/development/services-and-ipc) and
[Media](/development/media-pipeline).
