# Audio

Audio is handled in two ways. Capture sessions can write audio into MP4
segments or into a separate WAV file, while standalone methods cover direct
recording, playback, microphone selection, and volume. This firmware does not
expose a live audio stream endpoint.

## Pipeline

<Diagram
  src="/diagrams/audio-pipeline.svg"
  alt="Audio pipeline diagram showing three microphones feeding the WQ7036AX TDM codec, ALSA, media-pipeline and audiod, and capture or speaker outputs"
  caption="Three microphones and two speakers share the WQ7036AX codec; ALSA exposes one 16 kHz, four-slot capture stream."
/>

The microphone array is captured as four TDM slots at 16 kHz. Only one
process may hold the ALSA capture device at a time, so capture orchestration
arbitrates between recording and playback. In MP4 mode the left and right
channels are mixed to AAC stereo; WAV mode keeps all four slots and the
`audio.timing` sidecar.

## Formats

| Mode | Output | Notes |
| --- | --- | --- |
| `audio_mode: "mp4"` | AAC stereo audio in each video segment | Left and right microphone channels are used; middle microphone is omitted |
| `audio_mode: "wav"` | `audio.wav` plus `audio.timing` | 16 kHz, 16-bit, 4-channel raw audio |

A session with video defaults to MP4. A pure-audio session defaults to WAV.
Use `audio_mics` to select microphone indices and `audio_gain_db` to adjust
recording gain where supported.

A 30-second pure-audio capture:

```json
{"object":"regoggles.capture","method":"capture.start",
 "args":{"types":["audio"],"audio_mode":"wav","duration_s":30}}
```

## Microphones

`audio.status` reports available microphones, the selected microphones,
recording mode, volume levels, and supported capabilities. `audio.record.start`
and `audio.record.stop` control a standalone WAV track inside an existing
session directory.

For a pure-audio session, `enc: true` routes capture through the companion
chip's audio processor and produces one processed mono channel.
`audio.enc.get` and `audio.enc.set` inspect or change its noise-reduction
preset.

## Playback

`audio.play` plays a WAV from the music library by name or a session's
`audio.wav` by id. Use `audio.play.pause`, `audio.play.resume`, and
`audio.play.stop` to control playback. `audio.volume.get` and
`audio.volume.set` control the three playback volume groups.

`audio.list` and `audio.delete` manage files in the music library, and
`audio.tone` plays built-in notification tones. For method details, see the
[audio API object](/api/objects/audio),
[capture](/start/capture-sessions), and
[Media formats](/reference/formats/media).
