# regoggles.camera

Camera discovery, live streaming, still photos, and image orientation.
Streaming does not write to storage. Use
[`regoggles.capture`](/api/objects/capture) for synchronized recording.

## Methods

| Method | Purpose |
| --- | --- |
| `camera.list` | List cameras, presence, streaming state, orientation, and supported modes |
| `camera.status` | Active streams, selected modes, RTSP/WebRTC URLs, and recording state |
| `camera.flip.set` | Set horizontal/vertical flip for a camera |
| `camera.stream.start` | Start one or both cameras with `rtsp` and/or `webrtc` sinks |
| `camera.stream.stop` | Stop one camera or all cameras |
| `camera.record.start` | Low-level video-track primitive; normally driven by `capture.start` |
| `camera.record.stop` | Stop a low-level video recording |
| `camera.photo.capture` | Capture a full-resolution JPEG photo |
| `camera.led` | Configure or query automatic camera LED behavior |

## Streaming

`camera.stream.start` accepts `cam` or `cams`, an optional `main` mode
(`w`, `h`, `fps`, `bitrate`), and `sinks`. The default sink is `["rtsp"]`; add
`"webrtc"` for browser preview. `camera.status` returns the concrete RTSP and
WebRTC URLs.

```json
{"object":"regoggles.camera","method":"camera.stream.start",
 "args":{"cam":0,"sinks":["rtsp","webrtc"]}}
```

The external camera on expansion port 1 is hot-pluggable. If it is removed or
powered off, its active stream ends and a `camera.stream.down` event reports
the reason. The built-in camera remains independent.

## Photos and recording

`camera.photo.capture` writes a full-resolution JPEG. If `dir` is omitted, the
device creates a photo session and returns the file and thumbnail paths.
`camera.photo.done` reports completion.

`camera.record.start` is a low-level video-track primitive that expects an
existing session directory. Normal clients should use `capture.start`, which
creates the directory, starts all selected tracks, and writes `session.json`.

## Events and errors

Camera events include `camera.state`, `camera.stream.up`, `camera.stream.down`,
`camera.record.start`, `camera.record.stop`, `camera.record.error`, and
`camera.photo.done`.

- `400 E_INVAL`: invalid mode, sink, bitrate, or argument type.
- `404 E_NOENT`: camera absent or unsupported.
- `409 E_STATE`: camera or recording busy, or the external camera conflicts
  with an active ToF stream on the shared MIPI path.
- `501 E_NOT_SUPPORTED`: requested feature is not implemented.

See [Camera](/guides/camera), [Capture](/start/capture-sessions), and
[Events](/api/events).
