# regoggles.ota

Firmware upload, installation, progress, and rollback for the main board,
companion chip, and expansion-module bridges.

## Board

| Method | Purpose |
| --- | --- |
| `ota.status` | Current update state, active/inactive slot, progress, and boot confirmation |
| `ota.list.local` | List uploaded images available on the device |
| `ota.install.local` | Install an uploaded image |
| `ota.cancel` | Cancel an active installation by `install_id` |
| `ota.rollback` | Return to the previous main-board slot |

## Modules

| Method | Purpose |
| --- | --- |
| `ota.wq.status` / `ota.wq.install` | Companion-chip firmware status and installation |
| `ota.py32.status` / `ota.py32.install` / `ota.py32.rollback` | Camera-module bridge firmware |
| `ota.samd21.status` / `ota.samd21.install` | I/O-expansion firmware |

## Update flow

1. Upload the raw image to `POST /v1/ota/upload` with a `Content-Length`
   header. The endpoint accepts firmware up to 128 MiB and returns `202` with
   the device-side `path`, `sha256`, and `size`.
2. List uploaded images with `ota.list.local`.
3. Start an install with `ota.install.local` or the appropriate module method.
   The call returns `accepted: true` and an `install_id`.
4. Follow `ota.progress`; read `ota.status` or the module status for the final
   result.

Only one installation may run at a time across the board and all modules.
The main board uses A/B system slots. A new slot is confirmed after a healthy
boot; `ota.rollback` returns to the previous slot. `ota.cancel` cancels an
active install by `install_id`.

## Errors

- `400 E_INVAL`: malformed path or unsupported image.
- `404 E_NOENT`: image or module not found.
- `409 E_STATE`: another installation is already running.
- `501 E_NOT_SUPPORTED`: online update is unavailable for the installed
  module bootloader.

See [Updates](/guides/ota-and-recovery) and
[Bundle](/reference/hardware/firmware-bundle).
