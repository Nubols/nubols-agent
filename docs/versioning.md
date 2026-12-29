# Versions and updates

## Identify the running binary

```sh
nubols --version
```

This prints JSON with the release version, Git revision, dirty-build status and executable path. It does not initialize the TUI or load user configuration. A dirty build retains the release version; compare revisions when investigating differences.

Source archives without Git report revision unknown. The executable path identifies the running binary, not a presumed source checkout.

## Runtime API version

Authenticated `GET /version` exposes the release and API version. The protocol version is independent of the binary's release version. Clients can inspect `GET /runtime/capabilities` for supported features rather than assuming every runtime has the same routes.

See [HTTP authentication and discovery](api.md) for requests.

## Update safely

Follow [installation](installation.md#update-and-uninstall). Replacing an executable does not replace an already-running process. Desktop pins a bundled runtime; Cloud pins its workspace image. Updating a sibling source checkout does not update those hosts.

Local and Cloud data remain separate. Cloud **Restart workspace** replaces compute while preserving the persistent home; stopping and starting the same container alone does not adopt a new image.

## Bundled help

Configurer reports installation and version metadata and exposes indexed guides embedded when the binary was built. Moving the executable keeps those guides available. Reading documentation from another checkout does not change the running binary or its bundled help.

Contributor release and tagging instructions remain in `docs/development/releases.md`.
