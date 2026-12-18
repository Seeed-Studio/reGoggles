# Errors

Calls return an error body with an HTTP status:

```json
{"error": "E_STATE", "message": "a capture session is already running"}
```

`message` is intended for humans; clients should branch on the HTTP status
and `error` code. Invalid arguments are rejected before the method runs and
identify the offending argument in `message`.

An accepted response with `accepted: true` is not an error. It means the
operation is running and will finish through events or a status method.

| HTTP | `error` | Meaning |
| --- | --- | --- |
| 400 | `E_INVAL` | Missing/invalid argument, invalid JSON, or size limit exceeded |
| 401 | `E_PERM` | Missing or invalid token |
| 403 | `E_PERM` | Authenticated, but the role or account state forbids the call |
| 404 | `E_NOENT` | Unknown object, method, session, file, or absent hardware |
| 405 | `E_INVAL` | Wrong HTTP method for the route |
| 409 | `E_STATE` | Resource is busy or in a conflicting state |
| 413 | `E_INVAL` | Request body too large |
| 500 | `E_INTERNAL` | Internal device error |
| 501 | `E_NOT_SUPPORTED` | Hardware or firmware capability is not supported |
| 502 | `E_UNAVAILABLE` | A downstream device or service did not answer |
| 503 | `E_BUSY` | Connection or service capacity is exhausted |
| 504 | `E_TIMEOUT` | Method exceeded its time limit |

## Handling errors

- After `409 E_STATE`, read the current status before retrying. The response
  can include a `reason`, such as `storage_full` or `thermal`.
- Treat `409` as a state conflict unless the operation is explicitly
  idempotent. Do not blindly retry a timed-out mutation, because the device
  may already have executed it.
- On a first-run device, inspect `must_change_password` before presenting
  other calls to the user.
- Use `message` for diagnostics, not for branching. Branch on the HTTP status
  and `error` code.

Permission behavior is described in [Auth](/api/authentication). Each object
page lists method-specific state errors.
