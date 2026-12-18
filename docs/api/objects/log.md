# regoggles.log

Log listing and tailing on the device. `log.list` includes normal daemon logs
and a virtual `dmesg` entry; `log.tail` returns the last requested lines from
one log.

## Methods

| Method | Purpose |
| --- | --- |
| `log.list` | List available logs with size and modification time |
| `log.tail` | Return the last requested number of lines from a log |

`log.tail` accepts a log name and an optional `lines` count (default 100,
maximum 1000). A missing log returns `404 E_NOENT`.

`log.list` returns `logs[]` entries with `name`, `bytes`, `mtime_ms`, and a
`virtual` flag for entries such as `dmesg`. `log.tail` returns the selected
`name`, a `lines[]` array, and `count`.

Support data is available through `GET /v1/log/bundle`. The bundle is streamed
as a ZIP archive containing device logs, health and version information, the
capability manifest, kernel logs, `system-info.txt`, and `versions.json`.
Log export requires an operator or admin account.

See [Diagnostics](/guides/diagnostics).
