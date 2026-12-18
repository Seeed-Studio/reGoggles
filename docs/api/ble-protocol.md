# BLE

The Bluetooth link is a transparent pipe for the same `/v1/call` envelope used
by HTTP. A paired host receives the same result or error model.

The link is intended for control and state events. File transfer and firmware
upload stay on Wi-Fi or USB.

## GATT

| Role | UUID |
| --- | --- |
| Service | `0xff11` |
| Write | `0xff13` |
| Notify | `0xff12` |

A write contains one JSON request:

```json
{"m":"POST /v1/call","p":{"object":"regoggles.system","method":"sys.info","args":{}},"id":1}
```

A response arrives as a notification:

```json
{"id":1,"code":0,"result":{"model":"reGoggles"}}
```

`code: 0` indicates success. Errors use `code: 1` and include `status`,
`error`, and `msg`, matching the HTTP error model.

Only one request may be outstanding at a time. Requests are handled in order,
and replies can be several notifications long. Large responses use the
fragmented form `{"id","seq","total","d"}`, where `d` is a segment of the
base64-encoded JSON body. Sort the fragments by `seq`, concatenate their `d`
strings, base64-decode the result once, and then parse the JSON body.

## Flow control

- One request may be in flight at a time.
- Messages larger than 508 bytes are fragmented. Response fragments use
  `{"id","seq","total","d"}`; pushed event fragments use
  `{"eid","seq","total","d"}` with their own id counter. `d` is a segment of
  the base64-encoded JSON body.
- The client must sort all fragments of a message by `seq`, concatenate their
  `d` strings, base64-decode the result once, and then parse the JSON body.
  Reply and event fragments are never interleaved.
- Each flush round sends at most 4 regular events; a round may end early to
  service a request, and the `ble.overflow` event does not count toward the
  four.
- Notifications are paced by credits. The companion returns one credit for
  each notification the controller has taken; fragments are sent only while a
  credit is available, with time-based pacing as a fallback for older
  companion firmware that sends none.
- If the event queue overflows, the bridge sends a
  `{"event":"ble.overflow","data":{"dropped":N}}` event before delivering later
  events.
- File transfer and firmware upload use Wi-Fi or USB.

## Subscription

Use `bt.events` to start or stop event notifications on the current link:

```json
{"object":"regoggles.bt","method":"bt.events","args":{"on":true,"filter":["capture.*","bt.*"]}}
```

Events use the same `{"event","data"}` envelope as WebSocket events. Events
larger than 508 bytes are split into `{"eid","seq","total","d"}` fragments,
which the client reassembles before parsing. The subscription belongs to the
link and survives a reconnect; events emitted while the link is down are not
replayed. `imu.samples` is never sent over BLE.

## Events

The paired BLE link is encrypted. Calls made over it are treated as
administrator calls and do not require `auth.login`.

Higher-level usage is documented under the
[Bluetooth API object](/api/objects/bt) and [BLE client](/integrations/ble-client).
