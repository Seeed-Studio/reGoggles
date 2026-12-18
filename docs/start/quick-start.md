# Quick start

This guide covers the minimum steps required to connect to a device and start
a capture.

::: warning Alpha firmware (0.1.0)
This firmware is an early alpha release and has not been fully tested. APIs
and session formats may change, and some features are previews. Do not use it
for production, safety-critical, or unattended operation; back up captured
data and keep the thermal policy enabled.
:::

## Requirements

- A device running the reGoggles firmware image.
- Network access to the device over USB NCM or Wi-Fi.
- A client with `curl` or the Python SDK.
- Device credentials. A freshly flashed device requires a password change
  before other API calls are allowed.

## Connect

<Diagram
  src="/diagrams/connection-paths.svg"
  alt="Connection paths diagram showing USB Type-C with NCM and adb, Wi-Fi hotspot or client mode, and Bluetooth Low Energy reaching the device control and media outputs"
  caption="Pick any path to reach the device API; USB and Wi-Fi also carry preview and file transfer."
/>

### USB NCM

Connect the device over USB. The device exposes a CDC NCM network at
`192.168.9.1`; the host address is `192.168.9.2`. adb debugging is available
alongside the network by default and can be turned off with the console switch
or `sys.usb.mode {"adb": false}` without affecting the network.

### Wi-Fi

Connect the device and your client to the same network. Devices advertise
`_regoggles._tcp.local` over mDNS, and the built-in console can show the
current address.

The device Wi-Fi radio is 2.4 GHz only — use a 2.4 GHz network; 5 GHz is not
supported.

The web console is available at:

```text
http://<device>/
```

Use the console to change the first-run password and complete basic setup.
The HTTP API is plaintext and should be used on a trusted local network; see
[Security](/project/security).

## Authenticate

`auth.login` is the only call that does not require a token:

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.auth","method":"auth.login","args":{"user":"root","password":"<password>"}}'
```

The response contains a token and the account role. Send it with subsequent
requests as `Authorization: Bearer <token>`:

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.system","method":"sys.info","args":{}}'
```

## API

Fetch the device's self-description before building a client:

```json
{"object":"regoggles.api","method":"api.manifest","args":{}}
```

The `api.manifest` result lists the objects, methods, parameter types, event
transports, and stream details available on this firmware. It is the contract
used by clients to discover supported operations.

## Capture

The following request records video and one IMU for 10 seconds:

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.capture","method":"capture.start","args":{"types":["video0","imu0"],"duration_s":10}}'
```

The call returns `accepted: true` and a session ID. Subscribe to
`/v1/events` with a filter such as `capture.*` to follow the session state.
The board has no RTC. If exact wall-clock timestamps are required, set the
clock with `sys.time.set` or network time before recording.

## Next

- [Control](/start/control-model) explains calls, events, and status snapshots.
- [Capture](/start/capture-sessions) covers tracks, lifecycle, and files.
- [Python SDK](/integrations/python-sdk) wraps the same API in a client.
- [API](/api/) lists methods, events, and error codes.
