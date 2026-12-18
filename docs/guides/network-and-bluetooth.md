# Connectivity

reGoggles can be reached over Wi-Fi, USB, and Bluetooth. The same object/method
API is available on all three paths; camera preview and file transfer use the
Wi-Fi or USB network.

<Diagram
  src="/diagrams/connection-paths.svg"
  alt="Connection paths diagram showing USB Type-C with NCM and adb, Wi-Fi hotspot or client mode, and Bluetooth Low Energy reaching the device and its control and media outputs"
  caption="USB, Wi-Fi, and Bluetooth all reach the same API; media preview runs on Wi-Fi or USB."
/>

## USB

The USB Type-C port is always a CDC NCM network. The device address is
`192.168.9.1` and the host receives `192.168.9.2`; the address is a `/32` so
it can coexist with the Wi-Fi hotspot at the same address.

adb debugging runs next to the network by default. adb is switched off with
the console switch, `sys.usb.mode {"adb": false}`, or the
`/etc/regoggles/usb-noadb` marker; the network stays up. A factory reset
removes the marker and turns adb back on.

```json
{"object":"regoggles.system","method":"sys.usb.mode","args":{}}
```

```json
{"object":"regoggles.system","method":"sys.usb.mode","args":{"adb":false}}
```

<Diagram
  src="/diagrams/usb-gadget.svg"
  alt="USB gadget diagram showing a host connected to a configfs gadget with ncm.usb0 and ffs.adb functions, usb0 at 192.168.9.1, adbd, and the usb-noadb marker"
  caption="The gadget links ffs.adb before ncm.usb0 so adb gets its bulk endpoints; the UDC has two bulk pairs and one interrupt endpoint on this SoC."
/>

`sys.usb.mode` also changes `ip` and `host_ip`. A change re-enumerates the
USB gadget, so an open USB connection drops for a few seconds.

## Wi-Fi

::: warning 2.4 GHz only
The Wi-Fi radio operates on the 2.4 GHz band only. It cannot see, join, or
serve 5 GHz networks: the device and the client must use a 2.4 GHz network,
or the USB NCM network.
:::

The network API controls Wi-Fi station (client) and hotspot modes:

| Task | Methods |
| --- | --- |
| Inspect link state | `wifi.status`, `wifi.radio` |
| Scan and connect | `wifi.scan`, `wifi.scan.results`, `wifi.sta.connect` |
| Manage saved networks | `wifi.sta.list`, `wifi.sta.save`, `wifi.sta.forget`, `wifi.sta.restore` |
| Run a hotspot | `wifi.ap.start`, `wifi.ap.stop` |

Scanning and connection use the accepted/event model. `wifi.scan` returns
immediately and `wifi.scan.done` reports the finished list. Station
connections report `wifi.connected` or `wifi.connect_failed`.

```json
{"object":"regoggles.network.wifi","method":"wifi.scan","args":{}}
```

```json
{"object":"regoggles.network.wifi","method":"wifi.sta.connect",
 "args":{"ssid":"office","psk":"<passphrase>"}}
```

Devices advertise `_regoggles._tcp.local` over mDNS with an instance name
based on the device identity. `discovery.list` and `discovery.known` expose
the device's discovery ledger.

Method details are listed under the
[Wi-Fi API object](/api/objects/network-wifi).

## Bluetooth

The Bluetooth Low Energy link is a transparent pipe for the same `/v1/call`
envelope used by HTTP. After pairing, clients can:

- call the same `regoggles.*` objects and methods;
- subscribe to events with `bt.events` (except high-rate `imu.samples`);
- open or close the pairing window with `bt.pairing.open`;
- manage the advertised name and class-of-device visibility.

The paired link is encrypted, and calls over BLE are treated as administrator
calls without a separate login step. File transfer and firmware upload use
Wi-Fi or USB.

Open a 120-second pairing window:

```json
{"object":"regoggles.bt","method":"bt.pairing.open","args":{"window_s":120}}
```

For the wire format, see [BLE](/api/ble-protocol). Higher-level APIs
are documented under the [Bluetooth API object](/api/objects/bt) and
[BLE client](/integrations/ble-client).
