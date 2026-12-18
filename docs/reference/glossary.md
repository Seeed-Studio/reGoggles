# Glossary

**Client** — Any program outside the glasses that calls the device API: the web
console, a phone app, a script, or a ROS 2 node.

**Gateway** — The service inside the device that exposes the control API. It
is the only network-facing process; `regogglesd` implements it.

**Daemon** — A device service that owns one hardware or system domain. Daemons
communicate over ubus.

**Companion chip** — The secondary chip that manages Bluetooth, buttons,
audio codec, and power control.

**Call** — One request to a method on an object, sent through `/v1/call` or
the equivalent BLE envelope.

**Accepted** — An immediate response to a long-running call indicating that
the device has started the work; completion is reported by events.

**Event** — A named message pushed by the device. State changes, progress,
and live sensor samples use events.

**Capture session** — One recording operation that writes selected tracks into
a single timestamped directory.

**Anchor** — A pair of monotonic and wall-clock values stored in `sys.info` or
`session.json` so device timestamps can be converted to wall time.

**A/B slot** — One of two main-board system partitions used for updates and
rollback. The inactive slot receives an update before the next boot.

**Track** — One data source in a capture session: video, audio, IMU, or ToF.

**Streaming** — Sending live camera frames to a viewer over RTSP or WebRTC
without writing them to storage.

**Live** — Delivering sensor samples through the event stream without writing
them to storage.

**Manifest** — The `session.json` file describing a capture session's state,
tracks, files, and time anchor.

**Lease** — Exclusive temporary use of a resource such as an IMU by a live
stream or recording operation.

**Owner** — The service responsible for a hardware or state resource. Other
components request operations through the owner.

**Self-describing** — A device that publishes its capabilities, objects, and
method signatures through `api.manifest`.

**API manifest** — The runtime description returned by
`regoggles.api / api.manifest`.

**Hot-plug** — Adding or removing a supported module while the device is
running. The owning service detects the change and ends or restarts only the
affected streams.
