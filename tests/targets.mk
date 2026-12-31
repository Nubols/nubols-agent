# Included by the root Makefile; shares runtime objects, flags and generated headers.
TEST_OBJ     = $(OBJ_DIR)/tests/stream_source_test.o
RUN_STATUS_TEST_OBJ = $(OBJ_DIR)/tests/run_status_bus_test.o
SESSION_MANAGER_TEST_OBJ = $(OBJ_DIR)/tests/session_manager_test.o
TOOL_POLICY_TEST_OBJ = $(OBJ_DIR)/tests/tool_policy_test.o
MCP_MANAGER_TEST_OBJ = $(OBJ_DIR)/tests/mcp_manager_test.o
AGENT_LOOP_TEST_OBJ = $(OBJ_DIR)/tests/agent_loop_test.o
TASK_SUPERVISOR_TEST_OBJ = $(OBJ_DIR)/tests/task_supervisor_test.o
HTTP_SECURITY_TEST_OBJ = $(OBJ_DIR)/tests/http_security_test.o
RUNTIME_INFO_TEST_OBJ = $(OBJ_DIR)/tests/runtime_info_test.o
RUNTIME_PATHS_TEST_OBJ = $(OBJ_DIR)/tests/runtime_paths_test.o
SELECTOR_VIEWPORT_TEST_OBJ = $(OBJ_DIR)/tests/selector_viewport_test.o
WEB_FETCH_TEST_OBJ = $(OBJ_DIR)/tests/web_fetch_test.o
WEB_SEARCH_TEST_OBJ = $(OBJ_DIR)/tests/web_search_test.o
FILE_TOOLS_TEST_OBJ = $(OBJ_DIR)/tests/file_tools_test.o
CODEX_STREAM_PARSER_TEST_OBJ = $(OBJ_DIR)/tests/codex_stream_parser_test.o
TRANSCRIPT_TEST_OBJ = $(OBJ_DIR)/tests/transcript_test.o
CHANGE_LEDGER_TEST_OBJ = $(OBJ_DIR)/tests/change_ledger_test.o
SECURITY_MODE_TEST_OBJ = $(OBJ_DIR)/tests/security_mode_test.o
MESSAGE_VIEW_TEST_OBJ = $(OBJ_DIR)/tests/message_view_test.o
CODEX_AUTH_TEST_OBJ = $(OBJ_DIR)/tests/codex_auth_test.o
OPENCODE_AUTH_TEST_OBJ = $(OBJ_DIR)/tests/opencode_auth_test.o
MODEL_CATALOG_TEST_OBJ = $(OBJ_DIR)/tests/model_catalog_test.o
PROVIDER_CONTRACT_TEST_OBJ = $(OBJ_DIR)/tests/provider_contract_test.o
DEBUG_LOG_TEST_OBJ = $(OBJ_DIR)/tests/debug_log_test.o


# JSON is part of nearly every test, so all linked ones get it.
JSON_OBJS = $(OBJ_DIR)/util/json.o $(OBJ_DIR)/yyjson.o
LINKED_TESTS = json_test history_file_test chat_file_test background_view_test capabilities_test chat_search_test codex_auth_test codex_stream_parser_test command_executor_test command_output_test command_owner_test command_tty_test commands_service_test configuration_documents_test configuration_service_test context_compaction_test debug_log_test environment_test hook_lifecycle_test http_admission_test http_security_test image_input_test job_budget_test json_io_test live_screen_test mcp_auth_test message_view_test model_catalog_test opencode_auth_test persistence_lock_test plan_limits_test platform_test run_service_test run_status_bus_test runtime_client_test runtime_info_test runtime_paths_test security_mode_test selector_viewport_test session_fork_edit_test session_manager_test sse_encoder_test stream_pacer_test stream_source_test task_supervisor_test terminals_test transcript_test turn_renderer_test usage_test web_fetch_test web_search_test
$(LINKED_TESTS): $(JSON_OBJS)

TEST_OBJS = $(patsubst tests/%.cc,$(OBJ_DIR)/tests/%.o,$(wildcard tests/*.cc))

test: conversation_parity_test tui_title_test continue_test stream_source_test run_status_bus_test session_manager_test tool_policy_test mcp_manager_test agent_loop_test task_supervisor_test http_security_test runtime_info_test runtime_paths_test selector_viewport_test web_fetch_test web_search_test file_tools_test codex_stream_parser_test codex_auth_test opencode_auth_test model_catalog_test provider_contract_test debug_log_test transcript_test change_ledger_test security_mode_test message_view_test restart_recovery_test inherited_model_route_test

.PHONY: inherited_model_route_test
inherited_model_route_test: nubols
	python3 tests/inherited_model_route_test.py ./nubols

debug_log_test: $(DEBUG_LOG_TEST_OBJ) $(OBJ_DIR)/util/debug_log.o $(OBJ_DIR)/cli/options.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/debug_log_test $^ -lpthread
	./$(OBJ_DIR)/debug_log_test

codex_auth_test: $(CODEX_AUTH_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/codex_auth_test $^ $(LIBS)
	./$(OBJ_DIR)/codex_auth_test

opencode_auth_test: $(OPENCODE_AUTH_TEST_OBJ) $(OBJ_DIR)/auth/opencode_auth.o $(OBJ_DIR)/auth/api_key_store.o $(OBJ_DIR)/session/history_file.o $(OBJ_DIR)/session/session.o $(OBJ_DIR)/runtime/usage/usage_ledger.o $(OBJ_DIR)/runtime/usage/usage_pricing.o $(OBJ_DIR)/runtime/paths.o $(OBJ_DIR)/runtime/wsl_side.o $(OBJ_DIR)/runtime/execution/run_context.o $(OBJ_DIR)/util/crypto.o $(OBJ_DIR)/util/json_io.o $(PLATFORM_OBJS) $(OBJ_DIR)/util/allocator.o
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/opencode_auth_test $^ $(LIBS)
	./$(OBJ_DIR)/opencode_auth_test

model_catalog_test: $(MODEL_CATALOG_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/model_catalog_test $^ $(LIBS)
	./$(OBJ_DIR)/model_catalog_test

provider_contract_test: $(PROVIDER_CONTRACT_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/provider_contract_test $^ $(LIBS)
	./$(OBJ_DIR)/provider_contract_test

test: image_input_test
image_input_test: $(OBJ_DIR)/tests/image_input_test.o $(OBJ_DIR)/tui/input_images.o $(OBJ_DIR)/linenoise.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/image_input_test $^ $(LIBS)
	./$(OBJ_DIR)/image_input_test

message_view_test: $(MESSAGE_VIEW_TEST_OBJ) $(OBJ_DIR)/http/message_view.o $(OBJ_DIR)/util/tool_display.o $(OBJ_DIR)/linenoise.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/message_view_test $^
	./$(OBJ_DIR)/message_view_test

restart_recovery_test: nubols
	bash tests/restart_recovery_test.sh ./nubols

security_mode_test: $(SECURITY_MODE_TEST_OBJ) $(OBJ_DIR)/security/security_mode.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/security_mode_test $^
	./$(OBJ_DIR)/security_mode_test

change_ledger_test: $(CHANGE_LEDGER_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/change_ledger_test $^ $(LIBS)
	./$(OBJ_DIR)/change_ledger_test

transcript_test: $(TRANSCRIPT_TEST_OBJ) $(OBJ_DIR)/tui/transcript.o $(OBJ_DIR)/tui/markdown.o $(OBJ_DIR)/util/tool_display.o $(OBJ_DIR)/linenoise.o $(OBJ_DIR)/runtime/input_images.o $(OBJ_DIR)/util/crypto.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $(OBJ_DIR)/transcript_test $^ $(LIBS)
	./$(OBJ_DIR)/transcript_test

codex_stream_parser_test: $(CODEX_STREAM_PARSER_TEST_OBJ) $(OBJ_DIR)/remote/codex_stream_parser.o $(OBJ_DIR)/remote/tool_protocol.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/codex_stream_parser_test $^
	$(OBJ_DIR)/codex_stream_parser_test

stream_source_test: $(TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/stream_source_test $^ $(LIBS)
	@set -eu; \
	port=$${NUBOLS_TEST_PORT:-18080}; \
	log=$${TMPDIR:-/tmp}/nubols-stream-source-test.log; \
	NUBOLS_TEST_PORT=$$port python3 tests/fixtures/provider_server.py >$$log 2>&1 & pid=$$!; \
	trap 'kill $$pid 2>/dev/null || true; wait $$pid 2>/dev/null || true' EXIT INT TERM; \
	ready=0; \
	for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do \
		if curl -s http://127.0.0.1:$$port/ >/dev/null 2>&1; then ready=1; break; fi; \
		if ! kill -0 $$pid 2>/dev/null; then cat $$log; exit 1; fi; \
		sleep 0.05; \
	done; \
	if [ $$ready -ne 1 ]; then cat $$log; echo "mock server did not start" >&2; exit 1; fi; \
	NUBOLS_TEST_URL=http://127.0.0.1:$$port/agent ./$(OBJ_DIR)/stream_source_test

run_status_bus_test: $(RUN_STATUS_TEST_OBJ) $(OBJ_DIR)/runtime/execution/run_status_bus.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/run_status_bus_test $^ -lpthread
	./$(OBJ_DIR)/run_status_bus_test

test: chat_search_test chat_search_route_test

.PHONY: chat_search_test chat_search_route_test
chat_search_route_test: nubols
	python3 tests/chat_search_route_test.py ./nubols

chat_search_test: $(OBJ_DIR)/tests/chat_search_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/chat_search_test $^ $(LIBS)
	./$(OBJ_DIR)/chat_search_test

session_manager_test: $(SESSION_MANAGER_TEST_OBJ) $(SHARED_OBJS) $(OBJ_DIR)/tui/context_view.o
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/session_manager_test $^ $(LIBS)
	./$(OBJ_DIR)/session_manager_test

tool_policy_test: $(TOOL_POLICY_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/tool_policy_test $^ $(LIBS)
	./$(OBJ_DIR)/tool_policy_test

mcp_manager_test: $(MCP_MANAGER_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/mcp_manager_test $^ $(LIBS)
	./$(OBJ_DIR)/mcp_manager_test

agent_loop_test: $(AGENT_LOOP_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/agent_loop_test $^ $(LIBS)
	./$(OBJ_DIR)/agent_loop_test

task_supervisor_test: $(TASK_SUPERVISOR_TEST_OBJ) $(OBJ_DIR)/runtime/execution/task_supervisor.o $(OBJ_DIR)/runtime/execution/background_events.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/task_supervisor_test $^ -lpthread
	./$(OBJ_DIR)/task_supervisor_test

http_security_test: $(HTTP_SECURITY_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/http_security_test $^ $(LIBS)
	./$(OBJ_DIR)/http_security_test

runtime_info_test: $(RUNTIME_INFO_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/runtime_info_test $^ $(LIBS)
	./$(OBJ_DIR)/runtime_info_test

runtime_paths_test: $(RUNTIME_PATHS_TEST_OBJ) $(OBJ_DIR)/runtime/paths.o $(OBJ_DIR)/runtime/wsl_side.o $(OBJ_DIR)/runtime/execution/run_context.o $(OBJ_DIR)/session/history_file.o $(OBJ_DIR)/session/session.o $(OBJ_DIR)/runtime/usage/usage_ledger.o $(OBJ_DIR)/runtime/usage/usage_pricing.o $(OBJ_DIR)/util/crypto.o $(OBJ_DIR)/util/json_io.o $(PLATFORM_OBJS) $(OBJ_DIR)/util/allocator.o
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/runtime_paths_test $^ $(LIBS)
	./$(OBJ_DIR)/runtime_paths_test

selector_viewport_test: $(SELECTOR_VIEWPORT_TEST_OBJ) $(OBJ_DIR)/tui/selector.o $(OBJ_DIR)/tui/display_lock.o $(OBJ_DIR)/linenoise.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/selector_viewport_test $^ -lpthread
	./$(OBJ_DIR)/selector_viewport_test

web_fetch_test: $(OBJ_DIR)/runtime/execution/run_context.o $(WEB_FETCH_TEST_OBJ) $(OBJ_DIR)/tools/web_fetch.o $(OBJ_DIR)/tools/firecrawl.o $(OBJ_DIR)/tools/registry.o $(OBJ_DIR)/auth/firecrawl_auth.o $(OBJ_DIR)/auth/api_key_store.o $(OBJ_DIR)/session/history_file.o $(OBJ_DIR)/session/session.o $(OBJ_DIR)/runtime/usage/usage_ledger.o $(OBJ_DIR)/runtime/usage/usage_pricing.o $(OBJ_DIR)/runtime/paths.o $(OBJ_DIR)/runtime/wsl_side.o $(OBJ_DIR)/util/crypto.o $(OBJ_DIR)/util/json_io.o $(PLATFORM_OBJS) $(OBJ_DIR)/util/allocator.o
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/web_fetch_test $^ $(LIBS)
	./$(OBJ_DIR)/web_fetch_test

web_search_test: $(OBJ_DIR)/runtime/execution/run_context.o $(WEB_SEARCH_TEST_OBJ) $(OBJ_DIR)/tools/web_search.o $(OBJ_DIR)/tools/firecrawl.o $(OBJ_DIR)/tools/registry.o $(OBJ_DIR)/auth/firecrawl_auth.o $(OBJ_DIR)/auth/api_key_store.o $(OBJ_DIR)/session/history_file.o $(OBJ_DIR)/session/session.o $(OBJ_DIR)/runtime/usage/usage_ledger.o $(OBJ_DIR)/runtime/usage/usage_pricing.o $(OBJ_DIR)/runtime/paths.o $(OBJ_DIR)/runtime/wsl_side.o $(OBJ_DIR)/util/crypto.o $(OBJ_DIR)/util/json_io.o $(PLATFORM_OBJS) $(OBJ_DIR)/util/allocator.o
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/web_search_test $^ $(LIBS)
	./$(OBJ_DIR)/web_search_test

file_tools_test: $(FILE_TOOLS_TEST_OBJ) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/file_tools_test $^ $(LIBS)
	./$(OBJ_DIR)/file_tools_test

$(OBJ_DIR)/tests/%.o: tests/%.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@


.PHONY: test stream_source_test run_status_bus_test session_manager_test tool_policy_test mcp_manager_test agent_loop_test task_supervisor_test http_security_test runtime_info_test runtime_paths_test selector_viewport_test web_fetch_test web_search_test file_tools_test codex_stream_parser_test transcript_test change_ledger_test security_mode_test message_view_test restart_recovery_test

.PHONY: session_fork_edit_test
test: session_fork_edit_test
session_fork_edit_test: $(OBJ_DIR)/tests/session_fork_edit_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/session_fork_edit_test $^ $(LIBS)
	./$(OBJ_DIR)/session_fork_edit_test

.PHONY: fork_edit_route_test
test: fork_edit_route_test
fork_edit_route_test: nubols
	python3 tests/fork_edit_route_test.py ./nubols

.PHONY: fork_tui_test
test: fork_tui_test
fork_tui_test: nubols
	python3 tests/fork_tui_test.py ./nubols
-include $(TEST_OBJS:.o=.d)

.PHONY: context_compaction_test
test: context_compaction_test
context_compaction_test: $(OBJ_DIR)/tests/context_compaction_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/context_compaction_test $^ $(LIBS)
	./$(OBJ_DIR)/context_compaction_test

.PHONY: startup_prompt_test
test: startup_prompt_test
startup_prompt_test: nubols
	python3 tests/startup_prompt_test.py ./nubols

.PHONY: tui_integration_test
test: tui_integration_test tui_http_mode_test
tui_integration_test: nubols
	python3 tests/tui_integration_test.py ./nubols

.PHONY: tui_http_mode_test
tui_http_mode_test: nubols
	python3 tests/tui_http_mode_test.py ./nubols

.PHONY: stream_pacer_test
test: stream_pacer_test
stream_pacer_test: $(OBJ_DIR)/tests/stream_pacer_test.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/stream_pacer_test $^
	./$(OBJ_DIR)/stream_pacer_test

.PHONY: selector_integration_test
test: selector_integration_test
selector_integration_test: selector_viewport_test
	python3 tests/selector_integration_test.py ./$(OBJ_DIR)/selector_viewport_test


.PHONY: turn_renderer_test
test: turn_renderer_test
turn_renderer_test: $(OBJ_DIR)/tests/turn_renderer_test.o $(OBJ_DIR)/tui/turn_renderer.o $(OBJ_DIR)/tui/markdown.o $(OBJ_DIR)/linenoise.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/turn_renderer_test $^
	./$(OBJ_DIR)/turn_renderer_test
-include $(OBJ_DIR)/tests/turn_renderer_test.d

.PHONY: rapid_resize_test
test: rapid_resize_test
rapid_resize_test: nubols
	python3 tests/rapid_resize_test.py ./nubols

# Optional native terminal emulator validation; normal tests need no JS packages.
TUI_JS ?= node
TUI_HEADLESS_PACKAGE ?= profiling/build/terminal/node_modules/@xterm/headless
.PHONY: tui_terminal_reflow_test
tui_terminal_reflow_test: nubols
	@test -d "$(TUI_HEADLESS_PACKAGE)" || { echo 'Optional xterm dependency missing; see tests/docs/terminal.md'; exit 1; }
	python3 tests/rapid_resize_test.py ./nubols profiling/build/terminal/rapid-resize.json
	$(TUI_JS) tests/replay_terminal.cjs profiling/build/terminal/rapid-resize.json "$(abspath $(TUI_HEADLESS_PACKAGE))"

.PHONY: sse_encoder_test http_admission_test
test: sse_encoder_test http_admission_test
sse_encoder_test: $(OBJ_DIR)/tests/sse_encoder_test.o $(OBJ_DIR)/util/tool_display.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/sse_encoder_test $^ -lpthread
	./$(OBJ_DIR)/sse_encoder_test

http_admission_test: $(OBJ_DIR)/tests/http_admission_test.o $(OBJ_DIR)/httplib.o $(OBJ_DIR)/util/debug_log.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/http_admission_test $^ $(LIBS)
	./$(OBJ_DIR)/http_admission_test

.PHONY: json_io_test
test: history_file_test
history_file_test: $(OBJ_DIR)/tests/history_file_test.o $(OBJ_DIR)/session/history_file.o $(OBJ_DIR)/util/json_io.o $(OBJ_DIR)/util/allocator.o $(OBJ_DIR)/linenoise.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/history_file_test $^ $(LIBS)
	./$(OBJ_DIR)/history_file_test

test: chat_file_test
chat_file_test: $(OBJ_DIR)/tests/chat_file_test.o $(OBJ_DIR)/http/chat_file.o $(OBJ_DIR)/session/history_file.o $(OBJ_DIR)/util/json_io.o $(OBJ_DIR)/util/allocator.o $(OBJ_DIR)/http/message_view.o $(OBJ_DIR)/util/tool_display.o $(OBJ_DIR)/util/crypto.o $(OBJ_DIR)/linenoise.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/chat_file_test $^ $(LIBS)
	./$(OBJ_DIR)/chat_file_test

test: json_test
json_test: $(OBJ_DIR)/tests/json_test.o
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/json_test $^
	./$(OBJ_DIR)/json_test

test: json_io_test
json_io_test: $(OBJ_DIR)/tests/json_io_test.o $(OBJ_DIR)/util/json_io.o $(OBJ_DIR)/util/allocator.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/json_io_test $^
	./$(OBJ_DIR)/json_io_test

.PHONY: live_screen_test
test: live_screen_test
live_screen_test: $(OBJ_DIR)/tests/live_screen_test.o $(OBJ_DIR)/linenoise.o $(OBJ_DIR)/tui/markdown.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/live_screen_test $^
	./$(OBJ_DIR)/live_screen_test
-include $(OBJ_DIR)/tests/live_screen_test.d

.PHONY: history_scroll_test
test: history_scroll_test
history_scroll_test: nubols
	python3 tests/history_scroll_test.py ./nubols
	python3 tests/history_scroll_test.py ./nubols scroll

.PHONY: terminal_position_test
test: terminal_position_test
terminal_position_test: nubols
	python3 tests/terminal_position_test.py ./nubols

.PHONY: tui_commands_test
test: tui_commands_test
tui_commands_test: nubols
	python3 tests/tui_commands_test.py ./nubols

.PHONY: catalog_providers_test
test: catalog_providers_test
catalog_providers_test: nubols
	python3 tests/catalog_providers_test.py ./nubols

.PHONY: hangup_save_test
test: hangup_save_test
hangup_save_test: nubols
	python3 tests/hangup_save_test.py ./nubols

.PHONY: continue_test
continue_test: nubols
	python3 tests/continue_test.py ./nubols

.PHONY: shared_runtime_test
test: shared_runtime_test
shared_runtime_test: nubols
	python3 tests/shared_runtime_test.py ./nubols

.PHONY: wsl_bridge_test
test: wsl_bridge_test
wsl_bridge_test: nubols
	python3 tests/wsl_bridge_test.py ./nubols
	python3 tests/wsl_phone_test.py ./nubols

.PHONY: phone_access_test
test: phone_access_test
phone_access_test: nubols
	python3 tests/phone_access_test.py ./nubols

.PHONY: phone_limits_test
test: phone_limits_test
phone_limits_test: nubols
	python3 tests/phone_limits_test.py ./nubols

.PHONY: architecture-test
test: architecture-test
architecture-test:
	python3 tests/architecture_boundaries.py
	python3 tests/architecture_boundaries_test.py

.PHONY: commands_service_test
test: commands_service_test
commands_service_test: $(OBJ_DIR)/tests/commands_service_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/commands_service_test $^ $(LIBS)
	./$(OBJ_DIR)/commands_service_test

.PHONY: run_service_test
test: run_service_test
run_service_test: $(OBJ_DIR)/tests/run_service_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/run_service_test $^ $(LIBS)
	./$(OBJ_DIR)/run_service_test

.PHONY: background_view_test
test: background_view_test
background_view_test: $(OBJ_DIR)/tests/background_view_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/background_view_test $^ $(LIBS)
	./$(OBJ_DIR)/background_view_test

.PHONY: hook_lifecycle_test
test: hook_lifecycle_test
hook_lifecycle_test: $(OBJ_DIR)/tests/hook_lifecycle_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/hook_lifecycle_test $^ $(LIBS)
	./$(OBJ_DIR)/hook_lifecycle_test

.PHONY: markdown_table_integration_test
test: markdown_table_integration_test
markdown_table_integration_test: transcript_test
	python3 tests/markdown_table_integration_test.py ./$(OBJ_DIR)/transcript_test

.PHONY: usage_test
test: usage_test
usage_test: $(OBJ_DIR)/tests/usage_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/usage_test $^ $(LIBS)
	./$(OBJ_DIR)/usage_test

.PHONY: tui_shell_test
test: tui_shell_test
tui_shell_test: nubols
	python3 tests/tui_shell_test.py ./nubols

.PHONY: tui_title_test
tui_title_test: nubols
	python3 tests/tui_title_test.py ./nubols

.PHONY: capabilities_test
capabilities_test: $(OBJ_DIR)/tests/capabilities_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/capabilities_test $^ $(LIBS)
	./$(OBJ_DIR)/capabilities_test
test: capabilities_test

.PHONY: command_executor_test
command_executor_test: $(OBJ_DIR)/tests/command_executor_test.o $(OBJ_DIR)/runtime/execution/command_executor.o $(OBJ_DIR)/security/security_mode.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/command_executor_test $^ -lpthread
	./$(OBJ_DIR)/command_executor_test
test: command_executor_test

.PHONY: mcp_auth_test
mcp_auth_test: $(OBJ_DIR)/tests/mcp_auth_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/mcp_auth_test $^ $(LIBS)
	./$(OBJ_DIR)/mcp_auth_test
test: mcp_auth_test

.PHONY: mcp_auth_adapters_test
mcp_auth_adapters_test: nubols
	python3 tests/mcp_auth_adapters_test.py ./nubols
test: mcp_auth_adapters_test

.PHONY: hook_reload_test
hook_reload_test: nubols
	python3 tests/hook_reload_test.py ./nubols
test: hook_reload_test

.PHONY: conversation_screen_test
test: conversation_screen_test
conversation_screen_test: nubols
	python3 tests/conversation_screen_test.py ./nubols

.PHONY: conversation_parity_test
conversation_parity_test: nubols
	python3 tests/conversation_parity_test.py ./nubols

.PHONY: configuration_service_test
configuration_service_test: $(OBJ_DIR)/tests/configuration_service_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/configuration_service_test $^ $(LIBS)
	./$(OBJ_DIR)/configuration_service_test

test: configuration_service_test
.PHONY: version_test
version_test: nubols
	python3 tests/version_test.py ./nubols
test: version_test

.PHONY: http_approval_test
test: http_approval_test
http_approval_test: nubols
	python3 tests/http_approval_test.py ./nubols

.PHONY: batch_test
test: batch_test
batch_test: nubols
	python3 tests/batch_test.py ./nubols

.PHONY: job_budget_test
test: job_budget_test
job_budget_test: $(OBJ_DIR)/tests/job_budget_test.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/job_budget_test $^ -pthread
	./$(OBJ_DIR)/job_budget_test

.PHONY: environment_test
test: environment_test
environment_test: $(OBJ_DIR)/tests/environment_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/environment_test $^ $(LIBS)
	./$(OBJ_DIR)/environment_test

.PHONY: shutdown_test
test: shutdown_test
shutdown_test: nubols
	python3 tests/shutdown_test.py ./nubols

.PHONY: command_owner_test
test: command_owner_test
command_owner_test: $(OBJ_DIR)/tests/command_owner_test.o $(OBJ_DIR)/runtime/execution/command_owner.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/command_owner_test $^ -lpthread
	./$(OBJ_DIR)/command_owner_test

.PHONY: persistence_lock_test
test: persistence_lock_test
persistence_lock_test: $(OBJ_DIR)/tests/persistence_lock_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/persistence_lock_test $^ $(LIBS)
	./$(OBJ_DIR)/persistence_lock_test


.PHONY: configuration_documents_test
configuration_documents_test: $(OBJ_DIR)/tests/configuration_documents_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/configuration_documents_test $^ $(LIBS)
	./$(OBJ_DIR)/configuration_documents_test
test: configuration_documents_test

.PHONY: configuration_documents_route_test
configuration_documents_route_test: nubols
	python3 tests/configuration_documents_route_test.py ./nubols
test: configuration_documents_route_test

.PHONY: chat_capabilities_test
chat_capabilities_test: nubols
	python3 tests/chat_capabilities_test.py ./nubols
test: chat_capabilities_test

.PHONY: user_subagent_route_test
user_subagent_route_test: nubols
	python3 tests/user_subagent_route_test.py ./nubols
test: user_subagent_route_test

.PHONY: terminal_stream_test
terminal_stream_test: nubols
	python3 tests/terminal_stream_test.py ./nubols
test: terminal_stream_test

.PHONY: cross_process_turn_test
test: cross_process_turn_test
cross_process_turn_test: nubols
	python3 tests/cross_process_turn_test.py ./nubols

.PHONY: persistence_fault_test
test: persistence_fault_test
persistence_fault_test: nubols
	python3 tests/persistence_fault_test.py ./nubols

.PHONY: provider_disconnect_test
test: provider_disconnect_test
provider_disconnect_test: nubols
	python3 tests/provider_disconnect_test.py ./nubols

.PHONY: reliability_workload_test
test: reliability_workload_test
reliability_workload_test: nubols
	python3 tests/reliability_workload_test.py ./nubols

.PHONY: reliability-test
reliability-test: provider_disconnect_test persistence_fault_test reliability_workload_test mcp_manager_test shutdown_test batch_test cross_process_turn_test persistence_lock_test restart_recovery_test

.PHONY: batch_contract_test
test: batch_contract_test
batch_contract_test: nubols
	python3 tests/batch_contract_test.py ./nubols

.PHONY: contributor-tools-test
test: contributor-tools-test
contributor-tools-test:
	python3 tests/contributor_tools_test.py

.PHONY: cloud_providers_test
test: cloud_providers_test
cloud_providers_test: nubols
	python3 tests/cloud_providers_test.py ./nubols

.PHONY: doctor_test
test: doctor_test
doctor_test: nubols
	python3 tests/doctor_test.py ./nubols

.PHONY: spend_limit_test
test: spend_limit_test
spend_limit_test: nubols
	python3 tests/spend_limit_test.py ./nubols

.PHONY: credential_helper_test
test: credential_helper_test
credential_helper_test: nubols
	python3 tests/credential_helper_test.py ./nubols

.PHONY: prompt_marker_test
test: prompt_marker_test
prompt_marker_test: nubols
	python3 tests/prompt_marker_test.py ./nubols

.PHONY: platform_test
test: platform_test
platform_test: $(OBJ_DIR)/tests/platform_test.o $(PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/platform_test $^ -lpthread
	./$(OBJ_DIR)/platform_test

.PHONY: update_command_test
test: update_command_test
update_command_test: nubols
	python3 tests/update_command_test.py ./nubols

.PHONY: plan_limits_test
test: plan_limits_test
plan_limits_test: $(OBJ_DIR)/tests/plan_limits_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/plan_limits_test $^ $(LIBS)
	./$(OBJ_DIR)/plan_limits_test

.PHONY: command_output_test
test: command_output_test
command_output_test: $(OBJ_DIR)/tests/command_output_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/command_output_test $^ $(LIBS)
	./$(OBJ_DIR)/command_output_test

.PHONY: terminals_test
test: terminals_test
terminals_test: $(OBJ_DIR)/tests/terminals_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/terminals_test $^ $(LIBS)
	timeout 120 ./$(OBJ_DIR)/terminals_test

.PHONY: command_tty_test
test: command_tty_test
command_tty_test: $(OBJ_DIR)/tests/command_tty_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/command_tty_test $^ $(LIBS)
	timeout 60 ./$(OBJ_DIR)/command_tty_test

.PHONY: tui_terminal_test
test: tui_terminal_test
tui_terminal_test: nubols
	python3 tests/tui_terminal_test.py ./nubols

.PHONY: chat_queue_test
test: chat_queue_test
chat_queue_test: nubols
	python3 tests/chat_queue_test.py ./nubols
	python3 tests/pending_input_test.py ./nubols

.PHONY: chat_cancel_test
test: chat_cancel_test
chat_cancel_test: nubols
	python3 tests/chat_cancel_test.py ./nubols

.PHONY: subagents_setting_test
test: subagents_setting_test
subagents_setting_test: nubols
	python3 tests/subagents_setting_test.py ./nubols

.PHONY: release_coordinator_test
test: release_coordinator_test
release_coordinator_test:
	python3 tests/release_coordinator_test.py

# Real PTY, isolated state and fixture provider only; no account/model calls.
test: tui_live_navigation_test
.PHONY: tui_live_navigation_test
tui_live_navigation_test: nubols
	python3 tests/tui_live_navigation_test.py ./nubols

.PHONY: steer_interrupt_test
test: steer_interrupt_test
steer_interrupt_test: nubols
	python3 tests/steer_interrupt_test.py ./nubols

.PHONY: chat_title_pin_test
test: chat_title_pin_test
chat_title_pin_test: nubols
	python3 tests/chat_title_pin_test.py ./nubols

.PHONY: legacy_home_test
test: legacy_home_test
legacy_home_test: nubols
	python3 tests/legacy_home_test.py ./nubols

.PHONY: chat_terminals_test
test: chat_terminals_test
chat_terminals_test: nubols
	python3 tests/chat_terminals_test.py ./nubols

.PHONY: step_text_history_test
test: step_text_history_test
step_text_history_test: nubols
	python3 tests/step_text_history_test.py ./nubols

.PHONY: run_error_history_test
test: run_error_history_test
run_error_history_test: nubols
	python3 tests/run_error_history_test.py ./nubols

.PHONY: live_turn_events_test
test: live_turn_events_test
live_turn_events_test: nubols
	python3 tests/live_turn_events_test.py ./nubols

.PHONY: paste_and_sign_in_test
paste_and_sign_in_test: nubols
	python3 tests/paste_and_sign_in_test.py ./nubols
test: paste_and_sign_in_test

.PHONY: runtime_client_test
runtime_client_test: $(OBJ_DIR)/tests/runtime_client_test.o $(filter-out $(OBJ_DIR)/main.o,$(NUBOLS_OBJS)) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/runtime_client_test $^ $(LIBS)
	./$(OBJ_DIR)/runtime_client_test
test: runtime_client_test

.PHONY: frontend_routes_test
frontend_routes_test: nubols
	python3 tests/frontend_routes_test.py ./nubols
test: frontend_routes_test

.PHONY: private_runtime_test
private_runtime_test: nubols
	python3 tests/private_runtime_test.py ./nubols
test: private_runtime_test

.PHONY: tui_sign_in_test
tui_sign_in_test: nubols
	python3 tests/tui_sign_in_test.py ./nubols
test: tui_sign_in_test

.PHONY: external_runtime_test
$(OBJ_DIR)/external_runtime_tui: $(OBJ_DIR)/tests/external_runtime_tui.o $(filter-out $(OBJ_DIR)/main.o,$(NUBOLS_OBJS)) $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LIBS)
external_runtime_test: nubols $(OBJ_DIR)/external_runtime_tui
	python3 tests/external_runtime_test.py ./nubols ./$(OBJ_DIR)/external_runtime_tui
test: external_runtime_test

.PHONY: ssh_connect_test
ssh_connect_test: nubols
	python3 tests/ssh_connect_test.py ./nubols
test: ssh_connect_test

.PHONY: https_connect_test
https_connect_test: nubols
	python3 tests/https_connect_test.py ./nubols
test: https_connect_test

.PHONY: antigravity_acp_test
antigravity_acp_test: nubols
	python3 tests/antigravity_acp_test.py ./nubols
test: antigravity_acp_test

.PHONY: send_message_test
test: send_message_test
send_message_test: nubols
	python3 tests/send_message_test.py ./nubols

.PHONY: added_providers_test tui_add_provider_test
added_providers_test: nubols
	python3 tests/added_providers_test.py ./nubols
tui_add_provider_test: nubols
	python3 tests/tui_add_provider_test.py ./nubols
test: added_providers_test tui_add_provider_test

.PHONY: workspace_entries_test
workspace_entries_test: nubols
	python3 tests/workspace_entries_test.py ./nubols
test: workspace_entries_test

.PHONY: wsl_side_test
test: wsl_side_test
wsl_side_test: $(OBJ_DIR)/tests/wsl_side_test.o $(SHARED_OBJS)
	$(CXX) $(CXXFLAGS) -o $(OBJ_DIR)/wsl_side_test $^ $(LIBS)
	./$(OBJ_DIR)/wsl_side_test
