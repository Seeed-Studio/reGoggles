# Control

Control uses one object/method model across HTTP, WebSocket, and Bluetooth. A
call names an object such as `regoggles.camera` and a method such as
`camera.stream.start`.

## Calls

Every control call goes to one endpoint:

```text
POST /v1/call
```

The request body names the object, method, and arguments:

```json
{
  "object": "regoggles.system",
  "method": "sys.info",
  "args": {}
}
```

A completed call returns a `result` object. A failure returns an error code, a
human-readable message, and an HTTP status:

```json
{"error": "E_STATE", "message": "a capture session is already running"}
```

## Long calls

Fast calls return their result directly. Operations that can take seconds,
such as starting a capture, connecting to Wi-Fi, or installing firmware,
return an accepted response immediately:

```json
{"result": {"accepted": true, "id": "20261127-101530"}}
```

The device continues the work in the background and reports progress through
events:

```text
WebSocket /v1/events
```

Each event contains a name and a data object:

```json
{"event": "capture.state", "data": {"active": true, "state": "recording"}}
```

Use the `filter` query parameter to subscribe to a prefix or a comma-separated
list, for example `?filter=capture.*,camera.*`.

<Diagram
  src="/diagrams/call-path.svg"
  alt="Sequence diagram of a control call passing from a client through regogglesd, ubus, and the owning service, with synchronous replies and asynchronous state events"
  caption="All transports use the same call path. Fast operations return directly; long-running operations return accepted and finish through state events."
/>

## State

Objects with persistent state expose a status method, such as
`capture.status` or `camera.status`. When the state changes, the device emits
an `X.state` event whose payload is the complete status rather than a delta.

After a reconnect, call the required status methods once and continue from
events. Events emitted while the client was disconnected are not replayed.

## Discovery

`api.manifest` on `regoggles.api` lists the device's capabilities, objects,
methods, parameter types, transports, and stream metadata. Clients should use
it instead of hard-coding the API surface.

## Auth and errors

`auth.login` is the only call that does not require authentication. Subsequent
requests carry `Authorization: Bearer <token>`. WebSocket and file download
URLs may use a token query parameter when an authorization header is not
available. See
[Auth](/api/authentication) and [Errors](/api/errors).

## Bluetooth

The BLE link carries the same call envelope as HTTP. Requests are written as
JSON and replies arrive as notifications. Use `bt.events` to subscribe to
events from a Bluetooth host. Files and firmware uploads use Wi-Fi or USB. See
[BLE](/api/ble-protocol).

## Next

- [Capture](/start/capture-sessions)
- [Conventions](/api/conventions)
- [API](/api/)
