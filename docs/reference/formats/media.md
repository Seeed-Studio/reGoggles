# Media formats

This page describes how recorded video, still images, and audio are stored.

| File | Content |
| --- | --- |
| `cam<N>-<time>-<seg>.mp4` | H.264 video segment, with AAC audio when audio mode is `mp4` |
| `cam<N>-<time>-<seg>.jpg` | Full-resolution first-frame thumbnail for the segment |
| `cam<N>-<time>.timing` | First/last frame timestamps and frame count per segment |
| `cam<N>.jpg` | Standalone full-resolution photo |
| `audio.wav` | 16 kHz, 16-bit, 4-channel raw audio when audio mode is `wav` |
| `audio.timing` | Audio frame-to-timestamp mapping points |

## Video

Video is stored as H.264 MP4 segments. Each segment is a separate file named
`cam<N>-<timestamp>-<segment>.mp4`. The file uses the same `CLOCK_BOOTTIME`
session clock as audio and IMU tracks; video PTS values are expressed in
device monotonic time.

For each segment, a matching timing file records:

```text
<segment> <first_frame_ts_ns> <last_frame_ts_ns> <frame_count>
```

First-frame thumbnails are written as `cam<N>-<timestamp>-<segment>.jpg` and
bound to the corresponding media file. Standalone photos are written as
`cam<N>.jpg`.

## Audio

Raw audio is written as a 16 kHz, 16-bit, 4-channel WAV file:

```text
audio.wav      # samples
audio.timing   # cumulative frame counts and timestamps
```

The four channels correspond to the device's microphone slots; unselected
microphones are zero-filled. When audio is embedded in video, each MP4
contains an AAC stereo track derived from the left and right microphone
channels.

`audio.timing` contains a timestamp for the first frame and further points at
roughly 10-second intervals. Use linear interpolation between timing points
to map an audio frame number to a device timestamp.

Video, audio, and IMU timestamps use `CLOCK_BOOTTIME` and map to wall time
directly with the session `anchor` in
[session.json](/reference/formats/session-json). ToF timestamps use
`CLOCK_MONOTONIC` and need the same no-suspend-since-boot condition or
suspend-offset compensation as described in
[.rgtof](/reference/formats/rgtof). Files still being written use a `.part`
suffix and are renamed when finalized.

See [Camera](/guides/camera), [Audio](/guides/audio), and
[Files](/guides/files-and-export).
