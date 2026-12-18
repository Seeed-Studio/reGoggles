# ToF

The optional ToF module on expansion port 2 provides a 54×42 depth field.
Port 2 accepts either this module or the general I/O expansion module; the two
cannot be used together.

## Pipeline

<Diagram
  src="/diagrams/tof-pipeline.svg"
  alt="ToF pipeline diagram showing the VL53L9 module feeding VIN4 and tofd, with sample events, frame binary, and .rgtof outputs"
  caption="The ToF module uses a pass-through video path; the ToF module and Camera 1 share a MIPI path."
/>

`tofd` owns the module: it starts and stops the stream, publishes summary
samples as events, serves the latest full frame, and writes `.rgtof` rows in
a capture session. Because Camera 1 uses the same MIPI path, stop ToF before
starting the external camera, and do not combine `tof` and `video1` in one
capture session.

## Stream

`tof.status` reports module presence and stream state. `tof.start` and
`tof.stop` control the depth stream. `tof.flip.set` changes the stored and
reported image orientation.

```json
{"object":"regoggles.tof","method":"tof.start","args":{"hz":30,"sample_hz":5}}
```

While streaming:

- `tof.samples` events provide summaries such as nearest zone, distance, and
  validity at the configured sample rate.
- `GET /v1/tof/frame.bin` returns the latest full frame as binary data.

```bash
curl -s -H 'Authorization: Bearer <token>' \
  http://<device>/v1/tof/frame.bin -o tof-frame.bin
```

The ToF module and external camera (`video1`) share a MIPI path. Stop ToF
before starting the external camera, and do not combine `tof` and `video1` in
one capture session.

## Record

Include `"tof"` in `capture.start` to write `tof.rgtof`. You can select
`tof_hz` and the stored planes with `tof_arrays` (`depth`,
`depth+amp`, or `all`).

```json
{"object":"regoggles.capture","method":"capture.start",
 "args":{"types":["video0","tof"],"duration_s":30,"tof_hz":30}}
```

The file layout and frame semantics are documented in
[`.rgtof` format](/reference/formats/rgtof). The methods are listed under the
[ToF API object](/api/objects/tof).

## Errors

If the module is absent, `tof.start` returns 404. If the module is present
but expansion port 2 is unpowered, enable the slot with `sys.module.power`
and retry. `tof.state` reports module removal and power-off reasons.
