# regoggles-audiod

`regoggles.audio` over ubus — the audio track of capture sessions that have
no video (see docs/start/capture-sessions.md). Sessions with video get their
audio from media-pipeline, which owns the ALSA device while a camera runs.

| method | args | reply |
|---|---|---|
| `audio.status` | — | engine, mode, recording, rec_file, rec_dir, rec_seconds, playing, play_file, duplex, format, error?, mics[{id,name}], mic_selected[], rec_gain_db, mic_select / mic_three / gain_ok (companion capability bits), volume{music_db, voice_db, tone_db, min_db, max_db} |
| `audio.record.start` | `dir`, `enc?`, `mics?`, `gain_db?` | `{file:"audio.wav", dir, rate, channels, enc, mics, gain_db}`; the dir must be an existing session dir (404 otherwise; 400 outside /mnt/UDISK/recordings); 409 E_STATE if already recording; 502 E_UNAVAILABLE if the WQ record bridge refuses; 400 for an unknown or repeated mic id, `mics` with `enc`, a gain outside -30..30 or a selection the firmware cannot do |
| `audio.record.stop` | — | `{file, bytes, seconds}`; 404 if not recording |
| `audio.play` | `name` or `id` | music-library .wav or a session's audio.wav; 409 if already playing, 404 if missing, 400 if not 16-bit PCM or the rate is out of range |
| `audio.play.stop` | — | `{ok:true}` |
| `audio.volume.get` | — | `{music_db, voice_db, tone_db, min_db, max_db}`; viewers may read it |
| `audio.volume.set` | `music_db?`, `voice_db?`, `tone_db?` | the same body; nothing to set or a value outside -96..-12 → 400; kept in /etc/regoggles/audio.conf and restored at start |

Every transition is published as `audio.state` carrying the full
`audio.status` body. The capture is opened by `audio.record.start` and
closed by `audio.record.stop` (the WQ gate no longer latches on CLOSE).

Files, written into the session dir: `audio.wav` — 16 kHz, all four TDM
slots (0 left mic, 1 right mic, 2 middle mic, 3 empty; an unselected mic is digital zero), S16_LE — and
`audio.timing` (`<frame> <boottime ns>`: the first frame, then a point per
10 s and at every gap). The WQ now and then starts its transmitter rotated
inside the TDM frame; the selection's mask says which slots must carry signal, so
the first periods are held until enough signal is in and the file always
holds the canonical order.
