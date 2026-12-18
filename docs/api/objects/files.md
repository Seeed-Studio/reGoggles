# regoggles.files

Session listing, storage status, download/export metadata, and cleanup. File
bytes are transferred through REST endpoints under `/v1/files/`.

## Methods

| Method | Purpose |
| --- | --- |
| `files.list` | List sessions newest-first with pagination and file metadata |
| `files.storage` | Report total/free storage and capture reserve thresholds |
| `files.delete` | Delete a finished session |
| `files.purge` | Delete finished sessions by age or free-space target |

## Listing and storage

`files.list` returns sessions newest-first with `limit` and `offset`. The
default page size is 50 and the maximum is 500. Responses include `count`,
`total`, `limit`, `offset`, and `more`. Each session contains its state, track
types, timestamps, size, and file table.

`files.storage` reports total and free space, used bytes, and the thresholds
that capture uses to reserve space and stop a recording safely.

## Transfer

| Request | Operation |
| --- | --- |
| `GET /v1/files/download?id=<session>&name=<file>` | Download one file with range and resume support |
| `GET /v1/files/export?ids=<session>[,<session>...]` | Stream one or more sessions as a ZIP archive |

Downloads can use an `Authorization` header or a `?token=` query parameter for
browser links. One session is exported at the top level; multiple sessions
are placed in per-session directories.

## Protection and errors

Files still being written use a `.part` suffix and are hidden from listings
until finalized. Active capture sessions are protected from deletion and
purge.

- `404 E_NOENT`: session or file not found.
- `409 E_STATE`: attempted deletion of an active session.

See [Files](/guides/files-and-export) and
[session.json](/reference/formats/session-json).
