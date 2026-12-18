# Media

Camera frames and audio take a different path from control calls.
`media-pipeline` handles capture, encoding, recording, and streaming;
`camerad` starts, supervises, and restarts it. `regogglesd` coordinates
sessions and owns the manifest, but media bytes never pass through the
gateway. The process has no public ubus object.

<Diagram
  src="/diagrams/media-pipeline.svg"
  alt="Media pipeline diagram showing control from regogglesd to camerad and media-pipeline, camera and audio inputs, MP4 and metadata writers, RTSP and WebRTC outputs, and still photo capture"
  caption="The gateway controls the session, camerad supervises the worker process, and media-pipeline owns the data path from inputs to files and streams."
/>

## Modes

- **Streaming** starts a camera pipeline and sends frames to RTSP and/or
  WebRTC consumers. It does not write the stream to storage.
- **Recording** writes one or more media tracks into a capture session
  directory, together with timing metadata and the session manifest.

The two modes can run together. A camera that is already streaming can begin
a capture without interrupting the preview.

## Responsibilities

- configure and start camera pipelines;
- encode video and write MP4 segments;
- mux audio into MP4 or write raw WAV audio;
- write timing files and first-frame thumbnails;
- capture still photos through the secondary video path;
- serve RTSP and in-process WebRTC streams;
- stop and flush files cleanly when a session ends or a camera module is
  removed.

The gateway owns session state and the manifest. `camerad` owns stream and
record lifecycles, restarts the media process when it fails, and sends
runtime recording commands through local control files. The WebRTC sink uses
libpeer from the `webrtcd` package and runs inside the media process.

For related behavior, see [Camera](/guides/camera),
[Capture](/start/capture-sessions), and
[Media formats](/reference/formats/media).
