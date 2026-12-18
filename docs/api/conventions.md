# Conventions

## Calls

Objects use names under `regoggles.` and contain methods such as `sys.info`,
`camera.stream.start`, or `files.list`.

All control calls go to one endpoint:

```text
POST /v1/call
Content-Type: application/json
Authorization: Bearer <token>
```

```json
{
  "object": "regoggles.system",
  "method": "sys.info",
  "args": {}
}
```

A successful call returns a result object:

```json
{"result": {"model": "reGoggles", "fw_version": "0.1.0"}}
```

Use `api.manifest` to discover the objects, methods, and argument types
supported by a device instead of hard-coding them.

## Long calls

A call that can complete within the request window returns its result
directly. An operation that takes longer returns an accepted response:

```json
{"result": {"accepted": true, "id": "20261127-101530"}}
```

Completion and progress are delivered as events. Keep the returned id when
present so later events and status calls can be correlated.

## Events

Events are delivered over `WebSocket /v1/events`. Each event contains a name
and a data object:

```json
{"event": "capture.state", "data": {"active": true, "state": "recording"}}
```

Use `?filter=capture.*,camera.*` to select event families. Events emitted
while disconnected are not replayed; read each required `X.status` once after
reconnecting and continue from `X.state` events.

Stateful objects expose a `status` method. When state changes, they emit an
`X.state` event whose payload is the complete new status.

## Authentication

`auth.login` is the only call that does not require a token. Subsequent HTTP
requests carry `Authorization: Bearer <token>`. See
[Auth](/api/authentication) for the login flow and roles.

## Errors

Errors use an HTTP status code and a JSON body:

```json
{"error": "E_STATE", "message": "a capture session is already running"}
```

Arguments are validated against manifest types. See [Errors](/api/errors) for
the status and error-code table.

## Pagination

Growing lists accept `limit` and `offset` and return:

```text
count, total, limit, offset, more
```

Items are ordered newest first unless an object page says otherwise.

## Versioning

Within the same `api_version`, parameters and response fields are additive;
existing fields are not removed. `api.manifest` reports `api_version` and
`schema_version`.

This documentation follows the repository firmware version. See
[Docs versions](/development/documentation-versioning) for the
release policy.
