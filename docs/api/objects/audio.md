# regoggles.audio

Audio recording, playback, microphone selection, and volume control.
Recording is file-oriented: capture sessions normally orchestrate audio, while
these methods provide the standalone track primitives and playback controls.

## Methods

| Method | Purpose |
| --- | --- |
| `audio.status` | Current recording/playback state, format, microphones, gain, and volumes |
| `audio.record.start` | Low-level raw audio recording into a session directory |
| `audio.record.stop` | Stop the low-level audio recording |
| `audio.enc.get` | Read the companion audio processor's noise-reduction preset |
| `audio.enc.set` | Change the noise-reduction preset or module switches |
| `audio.play` | Play a session `audio.wav` or a named music file |
| `audio.play.pause` | Pause playback |
| `audio.play.resume` | Resume playback |
| `audio.play.stop` | Stop playback |
| `audio.list` | List the music library |
| `audio.delete` | Delete a music-library file |
| `audio.volume.get` | Read the three output volume groups |
| `audio.volume.set` | Set one or more output volume groups |
| `audio.tone` | Play or stop a built-in notification tone |

## Recording

`audio.record.start` writes `audio.wav` and `audio.timing` into an existing
session directory. For a pure-audio session, `enc: true` routes capture
through the companion audio processor. `mics` selects microphone indices
(`0` left, `1` right, `2` middle), and `gain_db` adjusts input gain.

Capture sessions choose the output format automatically: MP4 sessions embed
stereo AAC in each video file, while WAV sessions store four raw channels.
Use the session-level options `audio_mode`, `audio_mics`, `audio_gain_db`, and
`enc` rather than calling the low-level recording methods directly.

## Playback

`audio.play` starts a named file from the music library or the `audio.wav` of a
session. `audio.play.pause`, `audio.play.resume`, and `audio.play.stop` control
the active playback. `audio.list` and `audio.delete` manage music-library
files, and `audio.tone` plays built-in notification sounds.

`audio.status` reports the current recording or playback state, format,
selected microphones, gain, and the three output volume groups. It emits
`audio.state` when that state changes.

## Errors

- `400 E_INVAL`: invalid microphone selection, gain, volume, or audio format.
- `404 E_NOENT`: session, file, or playback target does not exist.
- `409 E_STATE`: the audio device is already recording or playing, or the
  requested operation conflicts with the current state.
- `501 E_NOT_SUPPORTED`: the companion firmware does not support the requested
  encoder or microphone option.

See [Audio](/guides/audio) and [Media formats](/reference/formats/media).
