# regogglesd — application layer (REST/WebSocket over ubus)

The gateway between clients (browser console, BLE pipe, scripts) and the
C daemons. Python 3.10, stdlib only; `python3 -m regogglesd --listen
0.0.0.0:80` (init script S50regogglesd, respawned by the init loop).

What lives here — and what deliberately does not:

- **HTTP/WS**: `POST /v1/call` — the one control entry (every object and
  method, session included: `auth.login` is public, `api.manifest`,
  `sys.stats` are methods); byte streams stay REST (`/v1/files/download`,
  `/v1/files/export`, `/v1/ota/upload`, `/v1/audio/upload`,
  `/v1/log/bundle`); the `/v1/events` WebSocket, the `/v1/term` web
  terminal, and the consoles on disk (`regoggles-console` at `/`,
  `regoggles-console-debug` at `/debug`: files below `/usr/share/regoggles/`).
- **Gateway-owned objects** (answered in-process through the same
  `/v1/call`, so HTTP and BLE reach them alike): `regoggles.files`
  (list / storage / delete, session download + `ids=` export),
  `regoggles.log`, `regoggles.sensor.sensor.live.start / stop` (IMU live
  view over the events WebSocket), `regoggles.capture`. The BLE pipe's
  counters ride on `bt.status` as `bridge` (reply decorator in ubus.py).
- **`regoggles.capture` only composes**: it makes the session dir, calls
  the track primitives of camerad / media-pipeline, audiod and sensord in
  order, writes session.json, watches the tracks and publishes
  `capture.state`. No sensor→file data passes through Python — capture
  and storage are the daemons' job (docs/start/capture-sessions.md).
- **BLE transparent pipe**: `/dev/wq_bt` ↔ `/v1/call` in-process
  (REGOGGLES_NO_BLE=1 disables it).

Conventions: docs/api/conventions.md; REST routes: docs/api/index.md.
