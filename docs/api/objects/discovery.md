# regoggles.discovery

Network discovery and the local device ledger. Devices advertise
`_regoggles._tcp.local` over mDNS with an instance name based on the device
serial and a service port of 80.

## Methods

| Method | Purpose |
| --- | --- |
| `discovery.list` | Find devices currently visible on the network |
| `discovery.known` | List devices recorded in the local ledger |
| `discovery.forget` | Remove a device from the ledger |

`discovery.list` performs a network lookup and waits for the scan result. A
lookup already in progress returns `409 E_STATE`. Found devices are also added
to the ledger with first-seen and last-seen timestamps. `discovery.known`
returns that ledger without starting a scan, and `discovery.forget` removes
one instance.

The advertised TXT record contains the device model, firmware version, boot
slot, and current IP address.

- `400 E_INVAL`: invalid instance identifier.
- `404 E_NOENT`: instance is not present in the local ledger.
- `409 E_STATE`: another discovery scan is already running.

See [Connectivity](/guides/network-and-bluetooth).
