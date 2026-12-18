# regoggles.tof

ToF depth streaming, frame access, and recording on expansion port 2.

## Methods

| Method | Purpose |
| --- | --- |
| `tof.status` | Module presence, stream state, orientation, rate, and frame summary |
| `tof.start` | Start the depth stream |
| `tof.stop` | Stop the depth stream |
| `tof.flip.set` | Set horizontal/vertical orientation |
| `tof.record.start` | Low-level `.rgtof` recording into a session directory |
| `tof.record.stop` | Stop the low-level ToF recording |
| `tof.record.status` | Report active ToF recordings |

## Stream and frames

`tof.start` accepts an optional frame rate `hz` and summary event rate
`sample_hz`. While streaming, `tof.samples` events provide compact summaries
(nearest zone, distance, and validity), and `GET /v1/tof/frame.bin` returns
the latest complete frame as binary data.

`tof.flip.set` changes the stored and reported orientation. `tof.stop` waits
for the stream to close before returning.

## Recording

Include `"tof"` in `capture.start` to write `tof.rgtof`. `tof_hz` selects the
frame rate and `tof_arrays` selects `depth`, `depth+amp`, or `all`.

The ToF module and external camera (`video1`) share a MIPI path. They cannot
stream or record at the same time. Port 2 also accepts the I/O expansion
module instead of ToF; the two modules are mutually exclusive.

## Events and errors

`tof.state` reports start, stop, and stream-loss reasons. `tof.samples` reports
the configured summary stream.

- `400 E_INVAL`: invalid rate or array selection.
- `404 E_NOENT`: module absent or session directory missing.
- `409 E_STATE`: stream already active, port unpowered, recording already
  active, or external camera using the shared MIPI path.

See [ToF](/guides/tof) and [.rgtof](/reference/formats/rgtof).
