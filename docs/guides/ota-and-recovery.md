# Updates

Firmware updates use two phases: upload an image to the device, then request
an install. `ota.progress` reports progress throughout the operation.

<Diagram
  src="/diagrams/ota-recovery.svg"
  alt="A/B update and recovery flow diagram: upload, install to the inactive slot, reboot, verify, confirm or roll back, and USB FEL if both slots fail"
  caption="An update writes the inactive slot; bootcount and a health check decide between confirmation, rollback, and USB FEL recovery."
/>

## Board

1. Upload the image to the REST upload endpoint.
2. List uploaded images with `ota.list.local`.
3. Install with `ota.install.local`.
4. Follow `ota.progress` and check `ota.status` for completion and boot-slot
   information.

```bash
curl -s -X POST http://<device>/v1/ota/upload \
  -H 'Authorization: Bearer <token>' \
  --data-binary @regoggles.swu
```

The upload response returns the device-side `path`, `sha256`, and `size`.
Pass `path` to `ota.install.local`.

The main board uses A/B update slots. A new slot is confirmed after a healthy
boot, and `ota.rollback` selects the previous slot. Do not remove power during
an update.

How the A/B fallback works:

- `ota.install.local` writes the image to the slot that is not running.
- The bootloader increments `bootcount` on every start of an unconfirmed slot.
- After a healthy boot the service confirms the slot and clears `bootcount`.
- Three failed starts switch back to the previous slot.
- If both slots fail, the bootloader enters USB FEL so a verified image can
  be flashed.

`ota.status` reports the running slot, the next slot, and the confirmation
state. `ota.rollback` is also available while the device is running.

## Modules

The OTA object also reports and installs firmware for the companion chip, the
external camera-module bridge, and the I/O expansion board:

- `ota.wq.status` / `ota.wq.install`
- `ota.py32.status` / `ota.py32.install` / `ota.py32.rollback`
- `ota.samd21.status` / `ota.samd21.install`

Some modules ship with firmware bundled in the image. The build verifies the
bundle against `firmware-bundle/MANIFEST`; see
[Bundle](/reference/hardware/firmware-bundle).

## Recovery

- **Rollback:** `ota.rollback` returns the main board to the previous slot.
  Module-specific rollback methods are listed above.
- **Factory reset:** `sys.factory.reset` without `confirm` returns a plan;
  with `confirm: true` it erases user data and the overlay, optionally keeping
  saved Wi-Fi networks with `keep_wifi: true`.
- **USB flashing mode:** `sys.reboot` with `{"mode": "efex"}` enters the
  board's USB flashing mode. If the device cannot boot, use the vendor
  recovery procedure described in
  [Flash](/start/flash-and-first-boot).

The complete method list is under the
[OTA API object](/api/objects/ota).
