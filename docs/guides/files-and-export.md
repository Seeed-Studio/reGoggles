# Files

Each capture session is stored in its own directory. The file API lists
session directories, reports available storage, and exposes files for
download or package export.

<Diagram
  src="/diagrams/session-files.svg"
  alt="Diagram of a capture session folder showing session.json, video, thumbnails, timing files, audio, IMU, and ToF outputs, with writers and readers around the folder"
  caption="Each service writes its own files. The session directory keeps them together for browsing, download, and export."
/>

## List

`files.list` returns sessions newest-first with pagination:

```json
{"object":"regoggles.files","method":"files.list","args":{"limit":20,"offset":0}}
```

Each entry includes the session id, state, track types, timestamps, total
size, and a file table. `files.storage` reports total and free space together
with the thresholds reserved for capture.

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.files","method":"files.list","args":{"limit":20,"offset":0}}'
```

## Transfer

File bytes use REST endpoints under `/v1/files/`, including single-file
download and whole-session export. A download can be interrupted and resumed.
Only finalized files are listed; files still being written use a `.part`
suffix. The session's `session.json` manifest is included in the file table
and describes the tracks, statistics, and time anchor.

```bash
curl -s -H 'Authorization: Bearer <token>' \
  'http://<device>/v1/files/download?id=<session>&name=session.json' \
  -o session.json

curl -s -H 'Authorization: Bearer <token>' \
  'http://<device>/v1/files/export?ids=<session>' \
  -o capture.zip
```

## Cleanup

`files.delete` removes a finished session. `files.purge` deletes finished
sessions by age or free-space target. Active capture sessions are never
deleted by purge.

For method details, see the [files API object](/api/objects/files) and
[capture](/start/capture-sessions). The manifest layout is documented
under [session.json](/reference/formats/session-json).
