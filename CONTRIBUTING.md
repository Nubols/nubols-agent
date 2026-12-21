# Contributing

Build on Linux with the dependencies in the README. Run `make -j2 test` before
submitting a behavioral change. Keep commits focused, explain the problem and
validation, and include meaningful regressions for bugs. Do not submit secrets,
private logs, generated binaries or build directories. Contributions to Nubols'
own code are submitted under the project MIT license; preserve third-party
licenses and attribution. Report vulnerabilities privately as described in
[SECURITY.md](SECURITY.md).

## Branch naming

Use `<type>/<short-description>` for working branches, with lowercase words
separated by hyphens.

| Type | Example |
| --- | --- |
| `feat` | `feat/claude-auth` |
| `fix` | `fix/provider-caching` |
| `docs` | `docs/linux-installation` |
| `refactor` | `refactor/session-storage` |
| `test` | `test/wsl-installation` |
| `chore` | `chore/update-dependencies` |

Keep `main` as the integration branch. Use `vX.Y.Z` for release tags, such as
`v0.2.0`. Do not add author or AI-tool prefixes to branch names.

## Contributor code quality

LLVM 18 tools are optional contributor dependencies. End users keep the normal
compiler/Make build or install a release artifact. Install `clang-format-18` and
`clang-tidy-18` to match CI; the tooling wrapper checks the LLVM major version.

`make format` applies the LLVM-based nanobench style (C++17, four spaces, 135
columns, LF endings). `make format-check` checks maintained C/C++ files without
rewriting them. JSON/HTTP vendor headers and generated build files are excluded;
the maintained linenoise fork is included. Keep mechanical formatting separate
from changes in behavior.

`make format-check` requires the tracked `.clang-format` and lists files needing
formatting without dumping per-token diagnostics. Run `make format`, review the
diff, and commit formatting changes together with the style file.

`make compilation-database` generates ignored `compile_commands.json` from
Make's actual source and test compiler invocations, including generated-header
include paths. `make lint` runs focused correctness and performance checks with
up to six workers (about 4 GB of memory). Set `LINT_JOBS` to limit analysis concurrency or `LINT_FILES` to
review specific translation units. Lint never automatically applies fixes.
Investigate each finding against ownership, callbacks and callers before
changing code. Diagnostics from third-party headers are outside our header
filter; project findings fail CI.

## Ownership

- `runtime/configuration/`: validated settings, document/entry editing,
  capability discovery, tool catalogs, rules, MCP authentication and neutral
  configuration commands. Persistence transactions stay below adapters.
- `runtime/execution/`: turns, lifecycle registration, delegation, supervision,
  command processes, budgets, approvals, hook execution and event channels.
- `runtime/usage/`: request identity, token/cost aggregation and pricing.
- Runtime paths, version identity and bundled documentation remain at the root
  because all groups use them.
- `http/configuration_routes.cc`: Runtime API registration and serialization
  for configuration/capability catalogs, revision-aware editing and MCP auth.
  Runtime services own validation, locking and mutation. `http_server.cc` owns
  server setup and the existing streaming/cancellation lifecycle.

Match public headers to their source responsibility. Do not introduce core
imports of TUI or HTTP adapters; `make architecture-test` enforces dependency
direction. Prefer direct functions and existing services over new abstraction
layers created solely to relocate code.

After substantive changes, run focused checks followed by `make -j2 test`.
For execution/storage changes, compare the existing offline HTTP/hook and real
PTY memory benchmarks with identical workloads before releasing the runtime.

`make test` only talks to fake servers. Before a release, and after changing a
provider adapter, run `make live-smoke`: it sends one text turn and one
`read_file` tool turn to every provider `nubols doctor` reports as ready,
using your own sign-ins, and prints each model, time, tokens and cost.
Unconfigured providers are skipped, an account at its usage limit is reported
as skipped, and the batch chats it creates are deleted. Narrow it with
`NUBOLS_SMOKE_PROVIDERS=ollama,openrouter` and pick models with
`NUBOLS_SMOKE_<PROVIDER>_MODEL` (required for Azure, Vertex AI and Bedrock,
which do not list models). It costs a few cents with API keys.

Before a release, run the [reliability gate](docs/reliability.md) for transport faults,
interrupted work, concurrent writes and bounded PTY/HTTP soak coverage.

## Developer build entry points

The root Makefile owns runtime builds and generated headers. Tests live in
`tests/targets.mk`, profiling in `profiling/targets.mk` and `profiling/size.mk`,
and contributor tooling in `mk/contributors.mk`. Each uses the same compiler
and source graph. Normal `make` builds the binaries only.

Use `make -j2 test` or `make -C tests -j2`; profiling starts with
`make profile-smoke` or `make -C profiling`. See [tests](tests/README.md) and
[profiling](profiling/README.md) for coverage, optional dependencies and cleanup.
`make profile-clean` removes reproducible profiling builds while retaining raw
results. Never place personal configuration or credentials in Git.

`resources/models/registry.json` is the compiled-in models.dev snapshot of
context windows and API prices. Refresh it before a release with
`scripts/update-model-registry.py` and review the diff; models that disappear
fall back to the runtime default.

## Local validation and releases

Run all applicable checks locally before committing or merging. GitHub Actions
is manual-only: pushes, PRs, merges, tags and schedules do not trigger jobs.
Use **Actions → select workflow → Run workflow** only when deliberately requested.
Manual GitHub-hosted runs still consume the account's minutes and storage.

Before a new version release, a GitHub CI run on the exact release revision is
recommended as an additional independent check. Verify every advertised native
platform and the actual artifacts before distribution; local Linux/WSL checks
do not certify Windows or macOS. Keep missing checks explicit. A green hosted
workflow does not replace real compatibility or installer evidence.

Run from the repository root with the documented native and contributor tools:

~~~sh
make format-check
make -j2 test
make -j2 nubols
make lint
make profile-test
make profile-smoke PROFILE_ARGS='--settle-seconds 0.2'
~~~

For C/C++ changes, also build and test with the supported Clang compiler, using
a clean separate checkout/build so existing GCC objects cannot mask the result:

~~~sh
make -j2 CXX=clang++-18 CC=clang-18
make -j2 test CXX=clang++-18 CC=clang-18
~~~

Run the local secret-history scanner before sharing changes. Before releases,
also run the complete Linux [artifact/installer gate](docs/linux-compatibility.md),
[reliability gate](docs/reliability.md), stress profiling and sanitizer checks
(`make -j2 profile` and `make -j2 profile-leaks`). Repeat affected consumers'
checks when Runtime API or artifact contracts change.

### Mandatory staging preview before tagging or pushing to `main`

**Do not tag a release or push to `main` until you have built and visually
verified the real staging Desktop app locally** from `../nubols-desktop`:

~~~sh
cd ../nubols-desktop
bun run preview:staging              # Windows WebView2 on WSL; Linux GTK on Linux
bun run preview:staging -- --windows # Explicit Windows native preview from WSL
bun run preview:staging -- --linux   # Explicit Linux GTK preview
bun run preview:staging -- --build   # Local portable/installer bundle
~~~

Open the **Terminal** panel, switch chats, inspect diffs/tooltips, and run a
real turn against your staging runtime before creating a version tag or
pushing to `main`.
