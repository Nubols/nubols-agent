# Container distribution plan

**Status: proposal for review. No public image, registry package, publishing
workflow or hosting change is created by this document.** Names below are
proposed; availability, namespace permissions and publication must be verified
before adding pull/run commands to the README.

## Decision in brief

Start with **GitHub Container Registry (GHCR)**, connected to the public
`Nubols/nubols-agent` repository. Ship one standalone Agent image first, not
another hosting platform. Keep Worker and the Cloud control plane private.
Docker Hub mirroring is a later discoverability decision, not a launch dependency.
AWS/Azure marketplaces are outside this proposal.

Self-hosting supplies software and control; managed Cloud supplies provisioning,
persistent workspaces, gateways, quotas, operations and upgrades. Publishing the
runtime image does not publish Worker or promise hosted-service equivalence.

## Image scope and ownership

Proposed package: **`ghcr.io/nubols/agent`**, initially **Linux amd64 only**, matching
the qualified Linux architecture. No ARM64/musl claim until separately qualified.

The existing managed workspace image already has multi-stage builds, a non-root
user, init/signal handling, health checks, persistent home and an optional separate
browser. Reuse its proven contracts; do not replace it or remove its useful
compiler/package-manager tools to win a size comparison.

The public package has a narrower job: run the organization-neutral Agent without
Worker identity, Cloud origin injection, provisioning APIs or `nubols-cloud`.
Its public packaging definition and standalone instructions should live with the
Agent. Worker remains owner of managed workspace images/lifecycle. Share release
identity and documented contracts, not a dependency on private source at build
or runtime. Do not copy the entire private workspace image into this repository.

### First image contract

- Build/package from an approved clean release revision, using a pinned glibc
  base compatible with the binary. Prefer the existing qualified artifact;
  verify dependencies and behavior on the image's exact base. Do not start a
  static/musl toolchain project just to reduce bytes.
- Include required libraries, CA certificates, Bash, Git and an init/reaper;
  run non-root. Model servers, Chromium, Node, Python, provider CLIs and toolchains
  are optional, not silently required for basic API-provider use.
- Document persistent state/workspace paths, UID/GID and bind-mount permissions.
  State and credentials never belong in an image layer or build argument.
- Support terminal, batch and HTTP modes; container entrypoint argument handling
  must be tested rather than assumed to match the managed workspace entrypoint.
- HTTP inside the container needs the correct listening bind; documented host
  publication should default to loopback. Keep bearer auth enabled, test token
  persistence/permissions and document TLS/reverse proxy for remote access.
- Describe image availability separately from sandbox support: the host kernel
  and container security profile determine whether requested Landlock confinement
  works. Never silently disable confinement to pass a smoke test.
- No privileged mode, host Docker socket, automatic host networking or bundled
  browser/profile. Container isolation is not a promise of microVM isolation.

A tools-heavy public workspace variant or separate browser image can follow only
if actual users need it. Start with one package, not a variant matrix.

## Versioning and provenance

| Reference | Meaning |
| --- | --- |
| `X.Y.Z-rN` | Immutable-by-release-policy image version: Agent version plus packaging/base revision |
| `sha256:…` | Exact registry content digest; deployment/reproducibility reference |
| `X.Y.Z` | Convenience alias for the latest approved packaging revision of that Agent version |
| `stable` | Latest manually approved stable image; mutable, not a production pin |

Never overwrite `X.Y.Z-rN`. GHCR tags themselves are not an immutability guarantee;
record the digest and enforce publisher policy. A base/security rebuild gets a
new `rN` even if Agent source is unchanged. No nightly/staging/latest tag family
is needed for the first release. Stable follows approved releases, never merely
a staging push or an unapproved main promotion.

Record OCI source/version/revision labels, base digest, Agent binary hash,
platform, installed package inventory/SBOM, dependency notices, image digest and
qualification results. The Agent's MIT license does not relicense every base
package. Keep binary provenance distinct from packaging revision. Add signatures
and a documented verification identity before making a signed-image claim.

## Publication flow — manual and approval-gated

1. Approve the standalone contract and package name; verify organization access.
2. Build a local candidate with **no push**, from the selected committed source
   and approved base. Never include home directories, `.env`, tokens or caches.
3. Qualify that exact candidate and retain evidence outside Git (below).
4. With explicit publication approval, push a versioned candidate to GHCR, verify
   its digest, source association and selected public visibility. New packages
   default to private; publishing a tag is not proof of anonymous availability.
5. Pull by digest into a clean environment and rerun standalone smoke checks.
   Verify an unauthenticated user can pull the intended public package.
6. Promote `X.Y.Z` and `stable` to the **same tested digest** after approval, then
   add real README commands and a release-note digest. Never rebuild on promotion.
7. On a bad release, move stable to a previously qualified digest and document
   withdrawal; preserve version history where safe. Restoring an image does not
   automatically downgrade or restore persistent data.

A future workflow must remain **`workflow_dispatch` only**, with no push, tag,
schedule or PR triggers. Do not dispatch hosted Actions or publish from this PR.
For a future explicitly approved workflow, use repository-scoped `GITHUB_TOKEN`
with `contents: read` / `packages: write`, verified repository/package linkage,
pinned actions and protected publication credentials. A deliberate local push
uses an operator-managed minimally scoped credential; never commit credentials
or put them in command arguments/logs. No registry token is needed for public pulls.

## Qualification before calling it ready to install

Reuse Agent/Worker tests and contracts where applicable; don't invent a second
benchmark system. The standalone image needs additional packaging assertions:

- Non-root identity, dependency inventory, provenance and clean secret scan.
- A deterministic provider text turn plus read/edit/Bash tool execution.
- Authenticated HTTP/SSE, denied unauthenticated access and responsive cancellation.
- State and edited files survive container replacement on documented volumes;
  test wrong volume ownership and actionable startup errors too.
- SIGTERM, child-process reaping and health behavior; interrupted tool/restart
  semantics match the recovery guide, not an automatic replay promise.
- Batch arguments/exit codes and interactive PTY operation work without Worker.
- Actual compressed transfer size, unpacked size and warm resource use recorded
  for that image; no reuse of the historical managed-image size as a current claim.
- Known-vulnerability/license review and applicable existing release gates;
  third-party subscription setup is optional and separately qualified.

The hosting worker's image and fleet remain unchanged. Publication is not a
Cloud rollout; replacing existing workspaces is a separate authorized operation.

## Maintenance and later registries

Assign an owner and review base/dependency security updates before advertising
support. Publish corrected `rN` images, retain supported digests, and state the
support window rather than imply indefinite maintenance. Distro fixes do not
reach a pinned image until it is rebuilt and qualified.

Mirror to Docker Hub only when demand justifies another credential/visibility
surface. Promote the same OCI content where possible; verify manifests/digests
rather than rebuilding separately. No marketplace billing, self-hosted Worker
license change, extra orchestration service or public private-repo links are
needed for the first release.

## References

- [Agent release process](../releases.md)
- [Linux artifact compatibility](../linux-compatibility.md)
- [Recovery boundaries](../recovery.md)
- [GitHub Container Registry: permissions, public pulls and labels](https://docs.github.com/en/packages/working-with-a-github-packages-registry/working-with-the-container-registry)

Before publication, review current registry terms, account limits and permissions.
This plan does not claim a free hosting quota or reserve a package name.
