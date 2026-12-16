# README translations and media

The root [English README](../../README.md) is canonical. This directory contains
translated entry points, not a second documentation site or an application
localization promise.

## Updating a translation

- Keep the same section order, capability scope, measured values, dates and
  limitations as English. Translate naturally; leave product names, commands,
  package identifiers and API paths intact.
- Update every language selector when adding a supported translation. Use
  language names rather than national flags.
- Share media from `docs/assets`; don't duplicate screenshots per language.
  Use descriptive localized alt text and check dark/light readability.
- Resolve links relative to this directory and check translated heading anchors.
- Keep install commands and platform support accurate. README language support
  does not imply the application is translated or a platform is qualified.
- When English changes, include corresponding translation updates in the same
  PR where practical. If a translation can't be updated, clearly identify it as
  stale instead of leaving obsolete claims presented as current.
- Review translations with a fluent speaker when available; initial translations
  require editorial review and must not imply external human certification.

## Media brief for this README refresh

The existing screenshot remains usable until replacement assets are supplied.
No broken image links, fictional mockups or invented demonstrations should ship.

Requested assets:

1. Optional transparent SVG wordmark/logo, legible in GitHub light and dark mode.
2. A populated workbench screenshot, approximately 1600 × 1000: readable task,
   tools/delegation, changed-file review and enough surrounding UI for context.
3. Optional 12–20 second demonstration: task → tools/delegation → result → review.
   Prefer a linked video with a static poster; at most one optimized inline GIF.

Use synthetic project/session data. Exclude tokens, private repository content,
personal paths and identifying account information. Keep text legible at about
900 px display width. Supply original captures plus optimized public versions;
measure asset size before embedding. No 3D device collage or baked-in marketing
text is needed. User-supplied assets require confirmation of redistribution rights.
