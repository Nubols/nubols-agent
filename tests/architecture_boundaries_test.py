#!/usr/bin/env python3
"""Exercise forbidden boundary examples in a separate synthetic checkout."""
import tempfile
import unittest
from pathlib import Path
from architecture_boundaries import violations

class BoundaryGuardTest(unittest.TestCase):
    def test_headers_alternate_extensions_and_angle_includes(self):
        with tempfile.TemporaryDirectory() as home:
            root = Path(home)
            cases = {
                "include/session/leak.h": "#include <http/sse_encoder.hpp>\n",
                "include/runtime/leak.hh": "#include \"tui/colors.hpp\"\n",
                "src/session/orchestration.cc": '#include "hooks/hooks_runner.hpp"\n',
                "src/runtime/orchestration.hpp": '#include "nebulad/work_queue.hpp"\n',
                "src/hooks/leak.cpp": "#include <httplib.h>\n",
                "src/http/leak.cxx": "#include <tui/transcript.hpp>\n",
                "include/tools/leak.hxx": "void f() { std::cerr << \"bad\"; }\n",
                "src/runtime/output.cc": "void f() { fprintf(stderr, \"bad\"); }\n",
                "src/runtime/color.cc": r'const char* x = "\033[31m";',
                "src/tui/run.cc": "void f() { run_turn(request); }\n",
                # Core layering: storage below config, tools below agent,
                # primitives must remain leaves.
                "src/session/upward.cc": '#include "config/config.hpp"\n',
                "include/tools/upward.hpp": '#include "agent/runner.hpp"\n',
                "src/runtime/execution/run_context.cc": '#include "session/session.hpp"\n',
                "src/config/upward.cc": '#include "runtime/configuration/configuration.hpp"\n',
            }
            for name, content in cases.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
            found = violations(root)
            for name in cases:
                self.assertTrue(any(item.startswith(name + ":") for item in found), name)

    def test_tui_cannot_import_runtime_or_server_internals(self):
        with tempfile.TemporaryDirectory() as home:
            root = Path(home)
            dependencies = [
                "runtime/execution/run_service.hpp", "session/session.hpp",
                "tools/bash.hpp", "agent/runner.hpp", "config/config.hpp",
                "auth/codex_auth.hpp", "remote/event_source.hpp", "hooks/hooks_runner.hpp",
                "security/security_mode.hpp", "platform/sandbox.hpp", "nebulad/work_queue.hpp",
                "http/http_server.hpp", "httplib.h", "../runtime/paths.hpp",
                "tui/../session/session_manager.hpp", "../../include/agent/context.hpp",
            ]
            expected = set()
            for name in ("src/tui/view.cc", "include/tui/view.hpp"):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("".join(f"#include <{dep}>\n" for dep in dependencies))
                expected.update(f"{name}: include {dep}" for dep in dependencies)
            self.assertEqual(violations(root), expected)

    def test_legitimate_adapters_and_oauth_transport(self):
        with tempfile.TemporaryDirectory() as home:
            root = Path(home)
            cases = {
                "src/http/log.cc": "std::cerr << message;\n",
                "src/tui/render.cc": "#include <client/runtime_api.hpp>\n#include <tui/colors.hpp>\nstd::cout << text;\n",
                "src/nebulad/main.cc": "#include <http/hook_sources.hpp>\n",
                "src/auth/codex_auth.cc": "#include \"httplib.h\"\n",
                "src/runtime/format.cc": "snprintf(buffer, n, \"%d\", value);\n",
                "src/session/store.cc": '#include "runtime/execution/run_context.hpp"\n#include "util/json_io.hpp"\n',
                "src/agent/runner.cc": '#include "tools/registry.hpp"\n#include "session/session.hpp"\n',
                "src/runtime/execution/run_service.cc": '#include "agent/runner.hpp"\n',
            }
            for name, content in cases.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
            self.assertEqual(violations(root), set())

if __name__ == "__main__":
    unittest.main()
