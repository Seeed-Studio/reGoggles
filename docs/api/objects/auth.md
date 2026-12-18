# regoggles.auth

Account login, session tokens, passwords, SSH keys, and persistent tokens for
paired Bluetooth hosts.

## Methods

| Method | Purpose |
| --- | --- |
| `auth.login` | Public login using username and password; returns a session token |
| `auth.logout` | Revoke the current token |
| `auth.check` | Inspect the current identity or validate a token |
| `auth.password.set` | Change an account password |
| `auth.password.restore` | Restore the root password to its factory state |
| `auth.token.issue` | Issue a persistent paired-host token (BLE only) |
| `auth.token.list` | List issued paired-host tokens |
| `auth.keys.list` | List allowed SSH public keys |
| `auth.keys.add` | Add an SSH public key |
| `auth.keys.del` | Remove an SSH public key by index |

## Roles

| Role | Access |
| --- | --- |
| `admin` | Full device administration |
| `operator` | Device control and normal operations; no key, factory-reset, or unpair access |
| `viewer` | Read-only methods explicitly allowed for viewers |

Login tokens expire after 12 hours and are extended while in use. A paired-host
token, issued by `auth.token.issue` over BLE, is persistent; its `user` is
`"paired"` and its `role` is `"operator"` (not a separate role). It is
revoked when the device forgets its Bluetooth pairings or performs a factory
reset. `auth.token.issue` is accepted only over the BLE link; the link's
encryption is the credential.

## First run

A freshly flashed or factory-reset device must change the default password
before normal API access is allowed. Until `auth.password.set` succeeds, the
network side accepts only `auth.login`, `auth.logout`, `auth.check`,
`auth.password.set`, `auth.password.restore`, `sys.info`, and `api.manifest`
on `/v1/call`; any other `/v1/call` that passes identity and role checks is
then rejected by the first-boot gate with `403 E_PERM` and
`must_change_password: true`, while other REST and WebSocket routes return
`403 E_PERM` without that field. The `auth.login` and `auth.check` responses
carry `must_change_password` so a client can start the password flow.

## Errors

- `401 E_PERM`: invalid credentials, missing token, or revoked token.
- `403 E_PERM`: insufficient role, `auth.token.issue` over HTTP, or a password
  change still required.
- `400 E_INVAL`: invalid password length or malformed request.

See [Auth](/api/authentication) for login examples, headers, and transport
details.
