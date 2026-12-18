# Camera

reGoggles supports a built-in camera (`cam 0`) and an external camera module
(`cam 1`) on expansion port 1. The external module is hot-pluggable. Camera
output can be streamed without storing it, or recorded as one track of a
synchronized capture session.

## Pipeline

<Diagram
  src="/diagrams/camera-pipeline.svg"
  alt="Camera pipeline diagram showing Camera 0 and Camera 1 feeding VIN, ISP, and VENC, with RTSP, WebRTC, photo, and MP4 capture outputs"
  caption="Both cameras share VIN, ISP, and VENC. Streaming, photos, and recording are separate outputs."
/>

The sensors feed one video-input path, the AI-ISP, and the hardware encoder.
Streaming and recording run on the encoded path; photos take a separate
single-buffer path so a live stream keeps running. Camera 1 and the ToF
module share a MIPI path and cannot stream at the same time.

## List

Use `camera.list` to query the available cameras and their modes:

```json
{"object":"regoggles.camera","method":"camera.list","args":{}}
```

Each camera entry reports its id, name, presence, streaming state, and
available `modes` (`w`, `h`, `fps`). `camera.status` returns active
streams, selected modes, recording state, and the URLs for the current RTSP
and WebRTC outputs.

## Stream

The `sinks` list selects the output paths. Use `["rtsp"]` for a video player,
or include `"webrtc"` for browser preview:

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.camera","method":"camera.stream.start","args":{"cam":0,"sinks":["rtsp","webrtc"]}}'
```

Use `camera.stream.stop` to stop a camera. To start both cameras, pass
`cams: [0, 1]` and query `camera.status` for the resulting URLs. Use
`camera.flip.set` to mirror or flip the image.

Streaming does not write to storage. Use a capture session to record one or
both cameras.

## Photo

`camera.photo.capture` writes a full-resolution JPEG. If `dir` is omitted, the
device creates a session directory for the photo and returns the file and
thumbnail paths. Follow `camera.photo.done` to know when the file is available
through `regoggles.files`.

```json
{"object":"regoggles.camera","method":"camera.photo.capture","args":{"cam":0,"quality":90}}
```

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.camera","method":"camera.photo.capture","args":{"cam":0,"quality":90}}'
```

## Hot plug

If the module on expansion port 1 is removed or powered off, an active
stream on `cam 1` ends and a `camera.stream.down` event is emitted. Query
`camera.list` or `sys.peripherals` to see whether the module is present.
The built-in camera is independent of the external module. For method details,
see the [camera API object](/api/objects/camera),
[capture](/start/capture-sessions), and
[expansion I/O](/reference/hardware/expansion-io).
