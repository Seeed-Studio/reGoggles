# regoggles.input

Input focus management, key injection, keymap configuration, and input
statistics. The device dispatches key events through a focus stack; the most
recently acquired focus owner receives them first.

## Methods

| Method | Purpose |
| --- | --- |
| `input.acquire.focus` | Push a focus owner onto the focus stack |
| `input.release.focus` | Remove a focus owner |
| `input.get.focus` | Query the current focus owner |
| `input.inject` | Inject a key press, release, or tap |
| `input.keymap.get` / `input.keymap.set` | Read or update the keymap |
| `input.stats` | Return input event and wake counters |

## Behavior

`input.acquire.focus` pushes a focus owner onto the stack and
`input.release.focus` removes it. `input.get.focus` returns the current owner.
`input.inject` sends a synthetic `press`, `release`, or `tap` through the same
dispatch path as a physical key.

Critical keys such as power bypass the focus stack. Short and double presses
of the volume keys also adjust the three output volume groups.

Key events are delivered as `input.key.<code>` events with the key code,
action (`short`, `double`, or `long`), timestamp, and current focus owner.
Use a filter such as `input.*` to subscribe.

## Errors

- `400 E_INVAL`: invalid key id, action, or keymap structure.
- `400 E_INVAL`: focus stack is full.
- `404 E_NOENT`: releasing an owner that is not in the focus stack.

See [Events](/api/events).
