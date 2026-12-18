# Versioning

## Firmware

Firmware uses a three-part release version (`vMAJOR.MINOR.PATCH`) and a UTC
build stamp (`YYYYMMDDTHHMMSSZ`). The release version changes at release time;
the build stamp changes for every build.

`sys.info` reports the firmware version, build stamp, commit identity, and
boot slot. Companion-chip and expansion-module firmware report their own
versions through `sys.peripherals` and the corresponding OTA status methods.

## Consistency

`sys.versions` compares the running device against the image:

- installed OpenWrt packages against the image version;
- running service versions against installed packages;
- loaded and on-disk kernel modules against the image module list;
- companion and module firmware against bundled firmware;
- runtime deployment state against the image.

The response includes `consistent` and a `problems` list. A mismatch can
indicate a package update waiting for a reboot, an overlay file that differs
from the image, or a module firmware mismatch.

Use `sys.versions.repair` to restore mismatched package files and kernel
modules from the running image without erasing user data. A factory reset is
the broader recovery path that clears user data and the overlay.

## A/B

The main board supports A/B slots. An update installs into the inactive slot
and is confirmed after a healthy boot; `ota.rollback` selects the previous
slot. Factory reset clears user data and the overlay using
`sys.factory.reset`.

## Versions

- `api.manifest` reports `api_version` and `schema_version`.
- Public documentation follows the firmware release version.
- The documentation site shows the active docs version and keeps released
  versions as immutable snapshots.

Documentation release rules are in
[Docs versions](/development/documentation-versioning). Firmware update
behavior is in [Updates](/guides/ota-and-recovery).
