# Docs versions

The public documentation is versioned with the firmware release. The site
shows the current documentation version in the top navigation and reads the
version list from `docs/versions.json`.

## Version

The current firmware version comes from:

```text
openwrt/target/v861/v861-regoggles/busybox-init-base-files/etc/regoggles_version
```

The VitePress configuration reads `REGOOGLES_VERSION` from that file and
prefixes it with `v` for display. `DOCS_VERSION` can override the displayed
version for a versioned deployment.

`docs/versions.json` holds the released version list and their site paths:

```json
{
  "versions": [
    { "label": "v0.1.0", "path": "/", "status": "current" }
  ]
}
```

## Release

1. Set the firmware version in `regoggles_version` and prepare the release
   notes.
2. Update `docs/versions.json` with the new release and its deployment path.
3. Build the documentation for that release with `DOCS_VERSION` and
   `DOCS_BASE`, for example `DOCS_BASE=/v0.1.0/`.
4. Publish the version as an immutable snapshot. Continue developing the
   next version from the main branch.
5. Keep old version snapshots unchanged; fix errors only in a new release.

Example build for a versioned deployment:

```bash
DOCS_VERSION=v0.1.0 DOCS_BASE=/v0.1.0/ npm run build
```

Each `versions.json` entry identifies the label and site path shown in the
version switcher:

```json
{"label": "v0.1.0", "path": "/", "status": "current"}
```

The docs version is separate from `api_version` and `schema_version` reported
by `api.manifest`. Each documentation release should state which API version
it describes.

## Compatibility

The version switcher lists the documentation releases that are published for
the site. A user who opens an older documentation version should use the
firmware and SDK versions recorded for that page; compatibility details
belong in the release notes.
