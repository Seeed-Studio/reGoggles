# Security

## Model

The device API is intended for a trusted local network. Treat network access
as part of the security boundary.

- HTTP control traffic is currently plaintext.
- BLE control traffic is protected by the paired Bluetooth link.
- Calls use role-based access (`admin`, `operator`, `viewer`). Paired BLE
  hosts are treated as administrators. Persistent paired tokens carry the
  operator role and are revoked by unpairing or factory reset.
- A freshly flashed or reset device requires the initial password to be
  changed before normal network API calls are allowed.
- Factory reset clears user data, the root filesystem overlay, account state,
  and Bluetooth pairings.
- Do not expose the device HTTP API directly to an untrusted network. Use
  network isolation or a trusted gateway when remote access is required.
- Login tokens are time-limited. Paired Bluetooth tokens are operator-level
  credentials and should be stored in the host application's secure storage.
- Support bundles and log exports can contain device identifiers and
  configuration. Share them only with trusted recipients.

See [Auth](/api/authentication) and [BLE](/api/ble-protocol) for credential
and transport behavior.

## Reporting

Report suspected security vulnerabilities privately to the maintainers using
the repository's published security contact. Do not include device
credentials, keys, personal data, or unpatched exploit details in public
issues.
