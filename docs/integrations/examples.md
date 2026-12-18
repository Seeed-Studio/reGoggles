# Examples

## Python examples

Standalone scripts under `sdk/python/examples/` demonstrate the main client
flows:

| Script | Transport | Demonstrates |
| --- | --- | --- |
| `http_tour.py` | HTTP | Login, device status, capture/files/API namespaces |
| `http_events.py` | HTTP | The event stream with a filter |
| `ble_tour.py` | BLE | Discovery, connection, and calls |
| `ble_events.py` | BLE | Starting event delivery, receiving events, stopping it |
| `ble_capture.py` | BLE | Following a capture session through `capture.state` |

Run the scripts from the repository using the device address and credentials
from your local environment. Do not commit real credentials.

```bash
cd sdk/python/examples
RG_HOST=<device> RG_PW=<password> python3 http_tour.py
RG_HOST=<device> RG_PW=<password> python3 http_events.py
python3 ble_tour.py
```

## On-device examples

The firmware also includes scripts under `/usr/share/regoggles/examples/` that
use the on-device client over ubus.

## More

- [Python SDK](/integrations/python-sdk)
- [BLE client](/integrations/ble-client)
- [API](/api/)
