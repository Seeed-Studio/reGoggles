# Testing

Testing is split between host-side checks and device-side tests. Some suites
require the regoggles hardware and peripherals; a change report should state
which checks ran and which remain hardware-dependent.

## Gates

The repository includes `scripts/run-gates.sh` for shell and repository
checks. Run it from the repository root before submitting a change:

```bash
scripts/run-gates.sh
```

## Suites

| Location | Focus |
| --- | --- |
| `tests/api_traverse.py` | Every published method exists, matches `api.manifest`, validates arguments, and enforces roles |
| `tests/api_stress.py` | Concurrent resource conflicts, connection limits, pagination, and malformed requests |
| `tools/bench/capture-check.py` | Capture combinations, track failures, gateway restart adoption, export, and deletion protection |
| `tools/bench/console-e2e.py` | Browser-level workflows on desktop and mobile viewports |
| `tools/bench/*` | Camera, audio, BLE, ToF, OTA, thermal, hot-plug, and soak checks |
| `sdk/python/` | Python BLE client and HTTP/BLE examples |
| `integrations/ros2/` | ROS 2 bridge unit tests (live bridge validation is tracked in the roadmap) |

Device suites run on the glasses with their credentials configured in the
environment. Host suites run from a normal development checkout. A test that
needs external hardware should report a skip rather than passing silently.

The device's `api.manifest` is the contract used to verify API coverage. A
change to an object or method should include corresponding tests and an
updated API page.

## Docs

The public documentation is a VitePress site under `docs/`:

```bash
cd docs
npm install
npm run build
```

The build checks internal links and page structure. See
[Contributing](/development/contributing) for the change checklist.
