.DEFAULT_GOAL := all
CXX      ?= g++
CC       ?= gcc
OPT      ?= -Os
CXXFLAGS = -std=c++17 -Wall -Wextra -Werror -DCPPHTTPLIB_ZLIB_SUPPORT $(if $(MBEDTLS_PREFIX),-DNUBOLS_USE_MBEDTLS -I$(MBEDTLS_PREFIX)/include) $(if $(CURL_PREFIX),-I$(CURL_PREFIX)/include) -I$(INC_DIR) -MMD -MP $(OPT) -ffunction-sections -fdata-sections
CFLAGS   = -I$(INC_DIR) $(OPT) -ffunction-sections -fdata-sections

# Optional profiling targets are defined after the normal source/build rules.

SRC_DIR = src
OBJ_DIR ?= obj
INC_DIR = include

# Default: dynamically link OS libcurl + OpenSSL (-lcurl -lcrypto -lz -lpthread).
# Optional minimal static builds (see scripts/build-minimal-mbedtls.sh and
# scripts/build-minimal-curl.sh):
#   - CURL_PREFIX + MBEDTLS_PREFIX: static libcurl + static mbedTLS (no OpenSSL/libcurl runtime deps)
#   - CURL_PREFIX only:             static libcurl + OS OpenSSL
ZLIB_LIB = $(if $(wildcard $(CURL_PREFIX)/lib/libz.a),$(CURL_PREFIX)/lib/libz.a,-lz)
ifdef CURL_PREFIX
    ifdef MBEDTLS_PREFIX
        LIBS = $(CURL_PREFIX)/lib/libcurl.a $(MBEDTLS_PREFIX)/lib/libmbedtls.a $(MBEDTLS_PREFIX)/lib/libmbedx509.a $(MBEDTLS_PREFIX)/lib/libmbedcrypto.a $(ZLIB_LIB) -lpthread
    else
        LIBS = $(CURL_PREFIX)/lib/libcurl.a -lssl -lcrypto $(ZLIB_LIB) -lpthread
    endif
else
    LIBS = -lcurl -lcrypto -lz -lpthread
endif

# Operating-system code lives only in src/platform/<os>/ behind the headers in
# include/platform/. A new OS adds a folder and a branch here.
ifndef PLATFORM
    ifeq ($(shell uname -s),Darwin)
        PLATFORM := darwin
    else
        PLATFORM := linux
    endif
endif
ifeq ($(PLATFORM),darwin)
    EXE_EXT =
    LDFLAGS += -Wl,-dead_strip
    PLATFORM_SRCS = $(wildcard $(SRC_DIR)/platform/darwin/*.cc) \
                    $(filter-out %/private_runtime.cc %/ssh_tunnel.cc,$(wildcard $(SRC_DIR)/platform/posix/*.cc)) \
                    $(SRC_DIR)/runtime/execution/command_owner.cc \
                    $(SRC_DIR)/platform/portable/polling_file_watch.cc
    NUBOLS_PLATFORM_SRCS = $(SRC_DIR)/platform/posix/private_runtime.cc $(SRC_DIR)/platform/posix/ssh_tunnel.cc
else ifeq ($(PLATFORM),windows)
    EXE_EXT = .exe
    CXXFLAGS += -D_WIN32_WINNT=0x0a00 -DCURL_STATICLIB
    LDFLAGS += -Wl,--gc-sections
    LIBS += -lws2_32 -lbcrypt -lcrypt32 -ladvapi32 -liphlpapi -luser32 -lshell32 -lole32 -loleaut32 -luuid
    PLATFORM_SRCS = $(filter-out %/private_runtime.cc %/ssh_tunnel.cc,$(wildcard $(SRC_DIR)/platform/windows/*.cc)) \
                    $(SRC_DIR)/platform/portable/polling_file_watch.cc
    NUBOLS_PLATFORM_SRCS = $(SRC_DIR)/platform/windows/private_runtime.cc $(SRC_DIR)/platform/windows/ssh_tunnel.cc
else
    EXE_EXT =
    LDFLAGS += -Wl,--gc-sections
    PLATFORM_SRCS = $(wildcard $(SRC_DIR)/platform/linux/*.cc) \
                    $(filter-out %/private_runtime.cc %/ssh_tunnel.cc,$(wildcard $(SRC_DIR)/platform/posix/*.cc)) \
                    $(SRC_DIR)/runtime/execution/command_owner.cc \
                    $(SRC_DIR)/platform/portable/polling_file_watch.cc
    NUBOLS_PLATFORM_SRCS = $(SRC_DIR)/platform/posix/private_runtime.cc $(SRC_DIR)/platform/posix/ssh_tunnel.cc
endif
PLATFORM_OBJS = $(PLATFORM_SRCS:$(SRC_DIR)/%.cc=$(OBJ_DIR)/%.o)

# macOS: libcurl comes with the system; OpenSSL 3 comes from Homebrew
# (brew install openssl@3). Sandbox mode is unavailable there.
ifeq ($(PLATFORM),darwin)
    OPENSSL_PREFIX ?= $(shell brew --prefix openssl@3 2>/dev/null)
    ifneq ($(OPENSSL_PREFIX),)
        CXXFLAGS += -I$(OPENSSL_PREFIX)/include
        CFLAGS += -I$(OPENSSL_PREFIX)/include
        LIBS := -L$(OPENSSL_PREFIX)/lib $(LIBS)
    endif
endif

# ── Source groups ─────────────────────────────────────────────────────────────
CORE_SRCS = \
    $(SRC_DIR)/runtime/input_images.cc \
    $(SRC_DIR)/runtime/pasted_images.cc \
    $(SRC_DIR)/util/allocator.cc \
    $(SRC_DIR)/util/crypto.cc \
    $(SRC_DIR)/util/debug_log.cc \
    $(SRC_DIR)/util/json.cc \
    $(SRC_DIR)/util/json_io.cc \
    $(SRC_DIR)/session/history_file.cc \
    $(SRC_DIR)/session/session.cc \
    $(SRC_DIR)/session/chat_title.cc \
    $(SRC_DIR)/auth/codex_auth.cc \
    $(SRC_DIR)/auth/opencode_auth.cc \
    $(SRC_DIR)/auth/firecrawl_auth.cc \
    $(SRC_DIR)/auth/api_key_store.cc \
    $(SRC_DIR)/config/env.cc \
    $(SRC_DIR)/config/agent_md.cc \
    $(SRC_DIR)/config/builtin_agents.cc \
    $(SRC_DIR)/config/frontmatter.cc \
    $(SRC_DIR)/session/session_manager.cc \
    $(SRC_DIR)/session/ask_first.cc \
    $(SRC_DIR)/session/session_explain.cc \
    $(SRC_DIR)/session/chat_registry.cc \
    $(SRC_DIR)/session/chat_search.cc \
    $(SRC_DIR)/runtime/execution/run_context.cc \
    $(SRC_DIR)/runtime/configuration/commands.cc \
    $(SRC_DIR)/runtime/configuration/chat_titles.cc \
    $(SRC_DIR)/runtime/configuration/configuration.cc \
    $(SRC_DIR)/runtime/configuration/configuration_documents.cc \
    $(SRC_DIR)/runtime/execution/hook_sources.cc \
    $(SRC_DIR)/runtime/configuration/capabilities.cc \
    $(SRC_DIR)/runtime/configuration/tool_catalog.cc \
    $(SRC_DIR)/runtime/configuration/rules.cc \
    $(SRC_DIR)/runtime/configuration/mcp_auth.cc \
    $(SRC_DIR)/runtime/usage/usage.cc \
    $(SRC_DIR)/runtime/usage/usage_ledger.cc \
    $(SRC_DIR)/runtime/usage/plan_limits.cc \
    $(SRC_DIR)/runtime/usage/usage_pricing.cc \
    $(SRC_DIR)/runtime/execution/command_executor.cc \
    $(SRC_DIR)/runtime/execution/run_registry.cc \
    $(SRC_DIR)/runtime/execution/run_service.cc \
    $(SRC_DIR)/runtime/execution/background_events.cc \
    $(SRC_DIR)/runtime/execution/session_notices.cc \
    $(SRC_DIR)/runtime/execution/steering.cc \
    $(SRC_DIR)/runtime/execution/hook_order.cc \
    $(SRC_DIR)/runtime/execution/subagent_service.cc \
    $(SRC_DIR)/runtime/execution/shell_command.cc \
    $(SRC_DIR)/runtime/execution/interactive_turn.cc \
    $(SRC_DIR)/runtime/configuration/model_picker.cc \
    $(SRC_DIR)/runtime/execution/process_state.cc \
    $(SRC_DIR)/runtime/execution/run_status_bus.cc \
    $(SRC_DIR)/runtime/execution/unread_chats.cc \
    $(SRC_DIR)/runtime/runtime_info.cc \
    $(SRC_DIR)/runtime/documentation.cc \
    $(SRC_DIR)/runtime/paths.cc \
    $(SRC_DIR)/runtime/wsl_side.cc \
    $(SRC_DIR)/runtime/execution/task_supervisor.cc \
    $(SRC_DIR)/security/security_mode.cc \
    $(PLATFORM_SRCS) \
    $(SRC_DIR)/config/config.cc \
    $(SRC_DIR)/config/ext_commands.cc \
    $(SRC_DIR)/config/rules.cc \
    $(SRC_DIR)/config/mcp.cc \
    $(SRC_DIR)/config/skills.cc \
    $(SRC_DIR)/config/hooks.cc

AGENT_SRCS = \
    $(SRC_DIR)/agent/prompt.cc \
    $(SRC_DIR)/agent/provider_factory.cc \
    $(SRC_DIR)/agent/subagent.cc \
    $(SRC_DIR)/agent/tool_executor.cc \
    $(SRC_DIR)/agent/context.cc \
    $(SRC_DIR)/agent/runner.cc \
    $(SRC_DIR)/remote/tool_protocol.cc \
    $(SRC_DIR)/remote/model_catalog.cc \
    $(SRC_DIR)/remote/added_providers.cc \
    $(SRC_DIR)/remote/model_registry.cc \
    $(SRC_DIR)/remote/provider_discovery.cc \
    $(SRC_DIR)/remote/provider_protocol.cc \
    $(SRC_DIR)/remote/provider_headers.cc \
    $(SRC_DIR)/remote/anthropic_source.cc \
    $(SRC_DIR)/remote/codex_stream_parser.cc \
    $(SRC_DIR)/remote/curl_source.cc \
    $(SRC_DIR)/remote/codex_source.cc \
    $(SRC_DIR)/remote/claude_cli_source.cc \
    $(SRC_DIR)/remote/antigravity_source.cc \
    $(SRC_DIR)/remote/plan_limit_sources.cc \
    $(SRC_DIR)/remote/provider_process.cc \
    $(SRC_DIR)/remote/stream_parser.cc \
    $(SRC_DIR)/remote/openai_source.cc

TOOL_SRCS = \
    $(SRC_DIR)/util/tool_display.cc \
    $(SRC_DIR)/tools/registry.cc \
    $(SRC_DIR)/tools/changes.cc \
    $(SRC_DIR)/tools/builtins.cc \
    $(SRC_DIR)/tools/bash.cc \
    $(SRC_DIR)/tools/command_output.cc \
    $(SRC_DIR)/tools/terminals.cc \
    $(SRC_DIR)/tools/terminal.cc \
    $(SRC_DIR)/tools/load_skill.cc \
    $(SRC_DIR)/tools/load_mcp.cc \
    $(SRC_DIR)/tools/read_file.cc \
    $(SRC_DIR)/tools/edit_file.cc \
    $(SRC_DIR)/tools/search_files.cc \
    $(SRC_DIR)/tools/list_files.cc \
    $(SRC_DIR)/tools/firecrawl.cc \
    $(SRC_DIR)/tools/web_fetch.cc \
    $(SRC_DIR)/tools/web_search.cc \
    $(SRC_DIR)/tools/set_agent.cc \
    $(SRC_DIR)/tools/configuration.cc \
    $(SRC_DIR)/tools/update_subagent.cc \
    $(SRC_DIR)/tools/list_subagents.cc \
    $(SRC_DIR)/tools/control_subagent.cc \
    $(SRC_DIR)/tools/create_subagent.cc \
    $(SRC_DIR)/tools/send_message.cc

TUI_RUNTIME_SRCS = \
    $(SRC_DIR)/tui/display_lock.cc \
    $(SRC_DIR)/tui/background_view.cc \
    $(SRC_DIR)/tui/chat.cc \
    $(SRC_DIR)/tui/runtime.cc \
    $(SRC_DIR)/client/connections.cc \
    $(SRC_DIR)/client/https.cc \
    $(SRC_DIR)/client/runtime_client.cc \
    $(SRC_DIR)/tui/terminal_capture.cc \
    $(SRC_DIR)/tui/selector.cc \
    $(SRC_DIR)/tui/markdown.cc \
    $(SRC_DIR)/tui/transcript.cc \
    $(SRC_DIR)/tui/turn_renderer.cc

TUI_CLI_SRCS = \
    $(SRC_DIR)/tui/input_images.cc \
    $(SRC_DIR)/tui/shell.cc \
    $(SRC_DIR)/tui/live_runs.cc \
    $(SRC_DIR)/tui/remote_terminal.cc \
    $(SRC_DIR)/tui/terminal_attach.cc \
    $(SRC_DIR)/tui/app.cc \
    $(SRC_DIR)/tui/responsive_turn.cc \
    $(SRC_DIR)/tui/session_print.cc \
    $(SRC_DIR)/tui/commands.cc \
    $(SRC_DIR)/tui/context_view.cc \
    $(SRC_DIR)/tui/usage_view.cc \
    $(SRC_DIR)/tui/context_commands.cc

HOOK_SRCS = \
    $(SRC_DIR)/hooks/hooks_runner.cc \
    $(SRC_DIR)/nebulad/template.cc \
    $(SRC_DIR)/nebulad/telegram.cc \
    $(SRC_DIR)/nebulad/cron.cc \
    $(SRC_DIR)/nebulad/inotify.cc

HTTP_SHARED_SRCS = \
    $(SRC_DIR)/httplib.cc \
    $(SRC_DIR)/http/security.cc \
    $(SRC_DIR)/http/wsl_bridge.cc \
    $(SRC_DIR)/http/phone_access.cc \
    $(SRC_DIR)/http/phone_rules.cc \
    $(SRC_DIR)/http/webhook_source.cc \
    $(SRC_DIR)/http/hook_sources.cc

SHARED_SRCS = $(HTTP_SHARED_SRCS) $(CORE_SRCS) $(AGENT_SRCS) $(TOOL_SRCS) $(TUI_RUNTIME_SRCS) $(HOOK_SRCS)

# ── nubols CLI ────────────────────────────────────────────────────────────────
NUBOLS_SRCS = \
    $(SRC_DIR)/main.cc \
    $(SRC_DIR)/cli/options.cc \
    $(SRC_DIR)/cli/batch.cc \
    $(SRC_DIR)/cli/batch_output.cc \
    $(SRC_DIR)/cli/doctor.cc \
    $(SRC_DIR)/cli/runtime_host.cc \
    $(SRC_DIR)/cli/connect.cc \
    $(SRC_DIR)/cli/shared_runtime.cc \
    $(NUBOLS_PLATFORM_SRCS) \
    $(SRC_DIR)/client/callback_listener.cc \
    $(SRC_DIR)/cli/update.cc \
    $(SRC_DIR)/http/agent_request.cc \
    $(SRC_DIR)/http/chat_file.cc \
    $(SRC_DIR)/http/command_view.cc \
    $(SRC_DIR)/http/message_view.cc \
    $(SRC_DIR)/http/session_json.cc \
    $(SRC_DIR)/http/http_server.cc \
    $(SRC_DIR)/http/configuration_routes.cc \
    $(SRC_DIR)/http/workspace_routes.cc \
    $(SRC_DIR)/http/terminal_routes.cc \
    $(SRC_DIR)/http/frontend_events.cc \
    $(SRC_DIR)/http/frontend_routes.cc \
    $(SRC_DIR)/http/frontend_view.cc \
    $(SRC_DIR)/http/auth_routes.cc \
    $(SRC_DIR)/http/provider_routes.cc \
    $(SRC_DIR)/http/chat_turn_routes.cc \
    $(SRC_DIR)/http/private_listener.cc \
    $(SRC_DIR)/http/connections_routes.cc \
    $(TUI_CLI_SRCS)

# ── nebulad-only ─────────────────────────────────────────────────────────────
NEBULAD_SRCS = \
    $(SRC_DIR)/nebulad/main.cc

C_SRCS = $(SRC_DIR)/linenoise.c $(SRC_DIR)/yyjson.c

# ── Object lists ──────────────────────────────────────────────────────────────
SHARED_OBJS  = $(SHARED_SRCS:$(SRC_DIR)/%.cc=$(OBJ_DIR)/%.o) $(C_OBJS)
NUBOLS_OBJS  = $(NUBOLS_SRCS:$(SRC_DIR)/%.cc=$(OBJ_DIR)/%.o)
NEBULAD_OBJS = $(NEBULAD_SRCS:$(SRC_DIR)/%.cc=$(OBJ_DIR)/%.o)
C_OBJS       = $(C_SRCS:$(SRC_DIR)/%.c=$(OBJ_DIR)/%.o)

ALL_OBJS = $(SHARED_OBJS) $(NUBOLS_OBJS) $(NEBULAD_OBJS)

all: nubols$(EXE_EXT) nubolsd$(EXE_EXT)

release:
	$(MAKE) clean
	$(MAKE) all OPT="-Os -flto=auto" LDFLAGS="$(LDFLAGS) -flto=auto"
	strip nubols$(EXE_EXT) nubolsd$(EXE_EXT)

nubols$(EXE_EXT): $(NUBOLS_OBJS) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^ $(LIBS)

nubolsd$(EXE_EXT): $(NEBULAD_OBJS) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $^ $(LIBS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Only strict JSON is read, and never nested deeper than a small thread's stack allows.
$(OBJ_DIR)/yyjson.o: CFLAGS += -DYYJSON_READER_DEPTH_LIMIT=2000 -DYYJSON_DISABLE_INCR_READER=1 -DYYJSON_DISABLE_FILE=1 -DYYJSON_DISABLE_UTILS=1

clean:
	rm -rf $(OBJ_DIR) nubols nubolsd

softclean:
	rm -rf $(OBJ_DIR)


.PHONY: all clean softclean live-smoke eval

# Real provider turns with your own credentials (costs cents); not part of `test`.
live-smoke: nubols
	python3 scripts/live-smoke.py ./nubols

# Graded coding tasks on a real model: make eval MODEL=provider/model EVAL_OUT=dir [BASELINE=summary.json]
eval: nubols
	@test -n "$(MODEL)" -a -n "$(EVAL_OUT)" || { echo "usage: make eval MODEL=provider/model EVAL_OUT=dir [BASELINE=summary.json]"; exit 2; }
	python3 -B profiling/coding_tasks/eval.py --binary ./nubols --model "$(MODEL)" --output "$(EVAL_OUT)" $(if $(BASELINE),--baseline "$(BASELINE)")
-include $(ALL_OBJS:.o=.d)

# Embed the tracked Configurer and Default profiles and the base instructions; user agent files override these fallbacks.
$(OBJ_DIR)/generated/configurer_profile.hpp: resources/agents/configurer.md
	@mkdir -p $(@D)
	@printf 'static constexpr const char kConfigurerProfile[] =\n' > $@.tmp
	@sed 's/\\/\\\\/g;s/"/\\"/g;s/^/"/;s/$$/\\n"/' $< >> $@.tmp
	@printf ';\n' >> $@.tmp
	@mv $@.tmp $@

$(OBJ_DIR)/generated/default_profile.hpp: resources/agents/default.md
	@mkdir -p $(@D)
	@printf 'static constexpr const char kDefaultProfile[] =\n' > $@.tmp
	@sed 's/\\/\\\\/g;s/"/\\"/g;s/^/"/;s/$$/\\n"/' $< >> $@.tmp
	@printf ';\n' >> $@.tmp
	@mv $@.tmp $@

$(OBJ_DIR)/generated/nubols_instructions.hpp: resources/agents/instructions.md
	@mkdir -p $(@D)
	@printf 'static constexpr const char kNubolsInstructions[] =\n' > $@.tmp
	@sed 's/\\/\\\\/g;s/"/\\"/g;s/^/"/;s/$$/\\n"/' $< >> $@.tmp
	@printf ';\n' >> $@.tmp
	@mv $@.tmp $@

$(OBJ_DIR)/config/builtin_agents.o: $(SRC_DIR)/config/builtin_agents.cc $(OBJ_DIR)/generated/configurer_profile.hpp $(OBJ_DIR)/generated/default_profile.hpp $(OBJ_DIR)/generated/nubols_instructions.hpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I$(OBJ_DIR)/generated -c $< -o $@

# `nubols update` runs the installer it was released with.
$(OBJ_DIR)/generated/embedded_installer.hpp: scripts/install.sh
	@mkdir -p $(@D)
	@printf 'static constexpr const char kEmbeddedInstaller[] =\n' > $@.tmp
	@sed 's/\\/\\\\/g;s/"/\\"/g;s/^/"/;s/$$/\\n"/' $< >> $@.tmp
	@printf ';\n' >> $@.tmp
	@mv $@.tmp $@

$(OBJ_DIR)/cli/update.o: $(SRC_DIR)/cli/update.cc $(OBJ_DIR)/generated/embedded_installer.hpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I$(OBJ_DIR)/generated -c $< -o $@

# Model limits snapshot (scripts/update-model-registry.py); refreshed copies live in <nubols-dir>/cache.
$(OBJ_DIR)/generated/model_registry_snapshot.hpp: resources/models/registry.json
	@mkdir -p $(@D)
	@printf 'static constexpr const char kModelRegistrySnapshot[] =\n' > $@.tmp
	@sed 's/\\/\\\\/g;s/"/\\"/g;s/^/"/;s/$$/\\n"/' $< >> $@.tmp
	@printf ';\n' >> $@.tmp
	@mv $@.tmp $@

$(OBJ_DIR)/remote/model_registry.o: $(SRC_DIR)/remote/model_registry.cc $(OBJ_DIR)/generated/model_registry_snapshot.hpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I$(OBJ_DIR)/generated -c $< -o $@

# Bundled documentation matches the compiled runtime, including relocated binaries.
BUNDLED_DOCS = docs/overview.md docs/config.md docs/agents.md docs/skills-commands-rules.md docs/hooks.md docs/mcp.md docs/subagents.md docs/versioning.md docs/input-images.md docs/installation.md docs/models.md docs/tui.md docs/sessions.md docs/files.md docs/permissions.md docs/configure-by-asking.md docs/automation.md docs/batch.md docs/api.md docs/environment.md docs/web.md docs/recovery.md docs/quickstart.md
$(OBJ_DIR)/generated/bundled_documentation.hpp: $(BUNDLED_DOCS) scripts/embed-documentation.sh
	sh scripts/embed-documentation.sh $@ $(BUNDLED_DOCS)

$(OBJ_DIR)/runtime/documentation.o: $(SRC_DIR)/runtime/documentation.cc $(OBJ_DIR)/generated/bundled_documentation.hpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I$(OBJ_DIR)/generated -c $< -o $@

.PHONY: FORCE_BUILD_VERSION
FORCE_BUILD_VERSION:
$(OBJ_DIR)/generated/build_version.hpp: VERSION scripts/build-version.sh FORCE_BUILD_VERSION
	@sh scripts/build-version.sh $@

$(OBJ_DIR)/runtime/runtime_info.o: $(SRC_DIR)/runtime/runtime_info.cc $(OBJ_DIR)/generated/build_version.hpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I$(OBJ_DIR)/generated -c $< -o $@


# Developer entry points share this build graph; normal make runs none of them.
include tests/targets.mk
include profiling/targets.mk
include mk/contributors.mk
