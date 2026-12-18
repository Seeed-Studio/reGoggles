# Contributing

Changes should keep the overlay buildable from a clean pinned SDK and keep the
public API, documentation, and tests in sync.

## Rules

1. Keep the overlay portable: no developer-local paths, credentials, or
   untracked build inputs in committed files.
2. Keep the SDK external and make build changes through `patches/**` or the
   overlay directories.
3. Make one logical change per commit and include tests or evidence for the
   affected area.
4. Update the corresponding documentation page and `api.manifest` contract
   when behavior or API methods change.
5. Write code comments, identifiers, and public documentation in English.
6. Do not commit build outputs, SDK checkouts, firmware archives, local
   configuration, or secrets.

For an API change, update the method table, parameter constraints, error
behavior, and any affected event payload. For a behavior change, check the
relevant guide and reference page in addition to the object page. For a build
or overlay change, verify the result from a clean SDK baseline.

## Checklist

- Run `scripts/run-gates.sh`.
- Run the relevant host and device tests, or state exactly which
  hardware-dependent checks remain.
- Build the documentation with `npm run build` in `docs/` and verify links.
- Confirm the build instructions still work from a clean pinned SDK.

See [Testing](/development/testing), [Build system](/development/build-system),
and [Conventions](/api/conventions).
