# regoggles.api

Runtime capability discovery. Query this object before building a client or
after a firmware update to learn which objects, methods, parameters, and
transports the running firmware supports.

## Methods

| Method | Purpose |
| --- | --- |
| `api.manifest` | Return the complete device contract |

```json
{"object":"regoggles.api","method":"api.manifest","args":{}}
```

The response contains model and firmware identity, `api_version`,
`schema_version`, capabilities, transport and stream information, and the
full object/method table with parameter types. Clients should treat this
response as the source of truth instead of hard-coding the API surface.

The top-level fields include:

- `device` — model, serial, firmware version, build identity, and slot;
- `api_version` and `schema_version` — compatibility identifiers;
- `capabilities` — supported feature names;
- `time` — the session clock (`clock`: `"boottime"`), whether wall time is
  valid, and `anchor`, the current mapping from monotonic time to wall time;
- `transports` and `streams` — supported transports and stream endpoints;
- `sync` — camera/IMU frame-sync state (`camera_imu`, `imus`);
- `calibration` — IMU calibration summary;
- `api` — `version` and `objects`, the objects, methods, and parameter
  definitions.

The call requires authentication like other `/v1/call` methods. Compare
`api_version` and `schema_version` when adapting a client to a new firmware
release.

See [Conventions](/api/conventions) and [Control](/start/control-model).
