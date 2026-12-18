# Auth

HTTP and WebSocket clients authenticate with a bearer token. Bluetooth clients
use the encrypted paired link as their credential and do not send a login
request.

## Token

Call `auth.login` to obtain a session token. It is the only public method
that does not require a token:

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.auth","method":"auth.login","args":{"user":"root","password":"<password>"}}'
```

The result contains `token`, `user`, `role`, `expires_in`, and
`must_change_password`. Send the token with subsequent calls:

```text
Authorization: Bearer <token>
```

WebSocket and file download URLs may use `?token=<token>` when an
`Authorization` header is unavailable. Avoid placing tokens in shared or
logged URLs.

Session tokens expire after 12 hours and are extended while in use.
`auth.logout` revokes the current token immediately. `auth.check` returns the
current identity, and `auth.check` with an explicit token validates that token.

## First run

A freshly flashed device starts in a must-change-password state. Until
`auth.password.set` completes, the network side accepts only `auth.login`,
`auth.logout`, `auth.check`, `auth.password.set`, `auth.password.restore`,
`sys.info`, and `api.manifest` on `/v1/call`. Any other `/v1/call` that passes
identity and role checks is then rejected by the first-boot gate with `403`,
`error: "E_PERM"`, and `must_change_password` set to `true`. Other REST routes
and WebSocket connections return `403 E_PERM` without the
`must_change_password` field.

The console guides the user through this flow. A client should check the
field on login and prompt for a new password before proceeding.

## Roles

| Role | Access |
| --- | --- |
| `admin` | Full device administration and account/key management |
| `operator` | Device control and normal operations |
| `viewer` | Read-only methods explicitly allowed for viewers |

The device supports `admin`, `operator`, and `viewer` roles. Password changes
require the old password. An operator can change its own account, and an
admin can change any account. `auth.password.restore` is admin-only.

Paired hosts can call `auth.token.issue` over BLE to obtain a persistent
token for later HTTP/WebSocket access. The token's `user` is `"paired"` and
its `role` is `"operator"`; `paired` is the token's user name, not a separate
role. The token is invalidated by `bt.devices.forget` or a factory reset.

## Bluetooth

The BLE control link is protected by Bluetooth pairing. Calls on a paired
link are treated as administrator calls and do not perform `auth.login`.
The first-run password gate applies only to network transports; a paired BLE
link remains usable for device recovery and provisioning.

Errors:

- `401 E_PERM`: invalid credentials, missing token, or revoked token.
- `403 E_PERM`: insufficient role, `auth.token.issue` over HTTP, or a
  password change still required.

The complete method list is under the [auth API object](/api/objects/auth).
Transport details are in [BLE](/api/ble-protocol).
