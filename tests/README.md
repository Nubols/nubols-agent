# Tests

Run from the checkout root with `make -j2 test`, or use `make -C tests -j2`.
A focused target also works through either entry point, for example
`make -C tests commands_service_test`. Compiler overrides propagate unchanged.

`targets.mk` declares the suite; the root build provides shared runtime objects,
compiler flags, dependency files and generated headers. Test binaries and objects
live under ignored `obj/`, not alongside sources.

## Coverage and supporting files

- `*_test.cc`: native runtime, persistence, provider parsing and rendering checks.
- `*_test.py`, `restart_recovery_test.sh`: HTTP, batch, PTY and process regressions.
- `architecture_boundaries.py`, its test and debt manifest: dependency rules.
- `contributor_tools_test.py`: formatting configuration and bounded CI diagnostics.
- `fixtures/provider_server.py`: local HTTP/SSE fixture used by stream-source tests.
- `mcp_fixture.py`, `mcp_http_fixture.py`, `firecrawl_test_server.hpp`: shared local
  fixtures kept beside their callers. These do not need production credentials.
- `replay_terminal.cjs`, `tui_resize_screen.mjs`: optional real-terminal emulation.
- `docs/terminal.md`: terminal validation procedures and optional JS dependencies.

The regular suite uses native build dependencies plus Python 3 and the curl CLI.
Optional xterm checks are outside `make test` and need Node.js or Bun plus
`@xterm/headless`. See [terminal validation](docs/terminal.md). The additional
`tui_resize_test.py` check accepts `--runtime` and `--xterm`; its `--help` lists
options. Profiling harness tests live in `profiling/` and run with
`make profile-test` or `make -C profiling test`.

Keep fixtures local and temporary homes isolated from actual user configuration.
Preserve meaningful regressions; remove a fixture only after checking every
caller and optional/manual workflow. Do not commit caches or recorded terminal
output. See [contributing](../CONTRIBUTING.md) and [security](../SECURITY.md).

## Comparing TUI appearance

Keep a copy of the reference binary outside the checkout. With Bun or Node.js
and the optional `@xterm/headless` package, run

```sh
python3 tests/tui_compare.py /path/to/reference/nubols ./nubols --runtime bun \
    --xterm /path/to/@xterm/headless/lib-headless/xterm-headless.js
```

The test drives each binary in a fresh PTY with the same offline provider. It
pauses the reply while it exercises the queue, restores a message, edits a
multiline draft and resizes the terminal. It compares rendered lines, styling,
wrapping, scrollback and cursor position at each checkpoint. Only the rotating
tip text is normalized. Intermediate animation timing is outside this check.
