CC = gcc
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    DEAD_STRIP = -Wl,-dead_strip
else
    DEAD_STRIP = -Wl,--gc-sections
endif
OPT_SIZE := $(shell $(CC) -Oz -E -x c /dev/null >/dev/null 2>&1 && echo -Oz || echo -Os)
BUILD_SHA := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
BUILD_DATE := $(shell date -u +%Y-%m-%d)
PROVENANCE := -DALMAZ_BUILD_SHA=\"$(BUILD_SHA)\" -DALMAZ_BUILD_DATE=\"$(BUILD_DATE)\"
CFLAGS = $(PROVENANCE) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 $(OPT_SIZE) -ffunction-sections -fdata-sections -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700
LIBS = $(DEAD_STRIP) -lcurl -lsqlite3 -lm -lpthread

SRCS = timeline_anomaly.c budget_store.c linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c telegram_adapter.c belya_channel.c health_watcher.c terminal_tui.c lsp_client.c agent_mesh.c research_inbox.c permissions.c build_info.c main.c
OBJS = $(SRCS:.c=.o)
BUILD_DIR = build
TARGET = $(BUILD_DIR)/almaz
DEPLOY_BIN = almaz
DEPLOY_SVC = almaz
DEPLOY_RESTART = systemctl restart $(DEPLOY_SVC)

TEST_SRCS = timeline_anomaly.c budget_store.c linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c telegram_adapter.c belya_channel.c health_watcher.c terminal_tui.c lsp_client.c agent_mesh.c research_inbox.c permissions.c build_info.c test_suite.c
TEST_TARGET = almaz_test
MCP_HTTP_TEST_TARGET = build/test_mcp_http

# Drives the real agent loop (request builder, JSON/SSE decode, tool-call
# parsing) against a scripted local model instead of a live provider.
LOOP_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_agent_loop.c
LOOP_TARGET = build/test_agent_loop

# Tool-authorisation contract: the classifier's tier for each call shape, and
# the gate's behaviour in permissive vs strict mode.
PERMS_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_permissions.c
PERMS_TARGET = build/test_permissions

HOLDOUT_SRCS = timeline_anomaly.c budget_store.c linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c telegram_adapter.c belya_channel.c health_watcher.c terminal_tui.c lsp_client.c agent_mesh.c permissions.c test_holdout.c
HOLDOUT_TARGET = almaz_holdout

CRUCIBLE_SRCS = timeline_anomaly.c budget_store.c linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c telegram_adapter.c belya_channel.c health_watcher.c terminal_tui.c lsp_client.c agent_mesh.c permissions.c test_crucible_adversarial.c
CRUCIBLE_TARGET = almaz_crucible

BENCHMARK_SRCS = timeline_anomaly.c budget_store.c linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c telegram_adapter.c belya_channel.c health_watcher.c terminal_tui.c lsp_client.c agent_mesh.c permissions.c benchmark_runner.c
BENCHMARK_TARGET = almaz_benchmark

WATCHDOG_TARGET = almaz-watchdog

all: $(TARGET) $(WATCHDOG_TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TARGET): $(OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LIBS)

$(WATCHDOG_TARGET): watchdog.c
	$(CC) $(CFLAGS) -o $@ watchdog.c $(DEAD_STRIP) -lcurl

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# Scheduler contract: a job's schedule decides when it fires.
test-cron: $(TARGET)
	$(CC) $(CFLAGS) -I. -o $(BUILD_DIR)/test_cron tests/test_cron.c $$(ls *.o | grep -v '^main.o$$') $(LIBS)
	./$(BUILD_DIR)/test_cron

# Phase 5a parity: --dump-prompt must reproduce a recorded turn without a model
# call, without touching the session DB, and deterministically across runs.
test-dumpprompt: $(TARGET)
	BELYA_BIN=$$(pwd)/$(TARGET) python3 tests/test_dump_prompt.py

test: $(TEST_TARGET) $(MCP_HTTP_TEST_TARGET)
	./$(TEST_TARGET)
	./$(MCP_HTTP_TEST_TARGET)

# Ephemeral port + readiness probe: a fixed port and a blind sleep fail
# whenever anything else on the host is bound there.
test-loop: $(LOOP_TARGET)
	@port=$$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()'); \
	  python3 tests/mock_model_server.py --port $$port --script tests/loop_script.json & \
	  pid=$$!; \
	  for i in $$(seq 1 60); do \
	    if python3 -c "import socket,sys;s=socket.socket();s.settimeout(0.2);sys.exit(0 if s.connect_ex(('127.0.0.1',$$port))==0 else 1)"; then break; fi; \
	    sleep 0.1; \
	  done; \
	  MODEL_MOCK_URL=http://127.0.0.1:$$port/v1/chat/completions ./$(LOOP_TARGET); \
	  rc=$$?; kill $$pid 2>/dev/null; wait $$pid 2>/dev/null; exit $$rc

$(LOOP_TARGET): $(LOOP_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(LOOP_SRCS) $(LIBS)

test-perms: $(PERMS_TARGET)
	./$(PERMS_TARGET)

$(PERMS_TARGET): $(PERMS_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(PERMS_SRCS) $(LIBS)

# One command for the release gate (CI runs the same set, in the same order).
verify: test test-cron test-dumpprompt test-loop test-perms
	@echo "verify: all targets passed"

$(MCP_HTTP_TEST_TARGET): mcp_http_selftest.c mcp_http.c mcp_client.c minijson.c mcp_http.h mcp_client.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ mcp_http_selftest.c mcp_http.c mcp_client.c minijson.c $(LIBS)

$(TEST_TARGET): $(TEST_SRCS)
	$(CC) $(CFLAGS) -o $@ $(TEST_SRCS) $(LIBS)

test_asan: $(TEST_SRCS)
	$(CC) $(PROVENANCE) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -g -fsanitize=address,undefined -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -o almaz_test_asan $(TEST_SRCS) $(LIBS)
	./almaz_test_asan

test-asan: test_asan

test-crucible: $(CRUCIBLE_TARGET)
	./$(CRUCIBLE_TARGET)

$(CRUCIBLE_TARGET): $(CRUCIBLE_SRCS)
	$(CC) $(CFLAGS) -o $@ $(CRUCIBLE_SRCS) $(LIBS)

test-crucible-asan: $(CRUCIBLE_SRCS)
	$(CC) $(PROVENANCE) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -g -fsanitize=address,undefined -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -o almaz_crucible_asan $(CRUCIBLE_SRCS) $(LIBS)
	./almaz_crucible_asan

holdout: $(HOLDOUT_TARGET)
	./$(HOLDOUT_TARGET)

test-holdout: holdout

$(HOLDOUT_TARGET): $(HOLDOUT_SRCS)
	$(CC) $(CFLAGS) -o $@ $(HOLDOUT_SRCS) $(LIBS)

benchmark: $(BENCHMARK_TARGET) $(TARGET)
	./$(BENCHMARK_TARGET)

arena: benchmark

$(BENCHMARK_TARGET): $(BENCHMARK_SRCS)
	$(CC) $(CFLAGS) -o $@ $(BENCHMARK_SRCS) $(LIBS)

# deploy: publish the built artifact to the path the service actually runs, respecting the
# immutable flag, and restart ONLY when the content really changed (H3/H4).
deploy: $(TARGET)
	@set -e; \
	if [ -e "$(DEPLOY_BIN)" ] && cmp -s "$(TARGET)" "$(DEPLOY_BIN)"; then \
	  echo "[deploy] $(DEPLOY_BIN) already matches $(TARGET) - no restart needed"; \
	else \
	  if [ -e "$(DEPLOY_BIN)" ] && ! chattr -i "$(DEPLOY_BIN)" 2>/dev/null; then \
	    echo "[deploy] REFUSED: cannot clear the immutable flag on $(DEPLOY_BIN)." >&2; \
	    echo "[deploy] Publishing is an OPERATOR action: the service runs without" >&2; \
	    echo "[deploy] CAP_LINUX_IMMUTABLE, so an agent cannot swap the running binary." >&2; \
	    echo "[deploy] Nothing was changed. Run make deploy as root outside the service." >&2; \
	    exit 1; \
	  fi; \
	  echo "[deploy] installing $(TARGET) -> $(DEPLOY_BIN)"; \
	  if [ -e "$(DEPLOY_BIN)" ]; then \
	    chattr -i "$(DEPLOY_BIN).lkg" 2>/dev/null || true; \
	    cp -a "$(DEPLOY_BIN)" "$(DEPLOY_BIN).lkg"; \
	    chattr +i "$(DEPLOY_BIN).lkg" 2>/dev/null || true; \
	  fi; \
	  install -m 0755 "$(TARGET)" "$(DEPLOY_BIN).new"; \
	  mv -f "$(DEPLOY_BIN).new" "$(DEPLOY_BIN)"; \
	  chattr +i "$(DEPLOY_BIN)" 2>/dev/null || true; \
	  $(DEPLOY_RESTART); \
	  if [ -x /usr/local/libexec/almaz/deploy_meta.sh ]; then \
	    /usr/local/libexec/almaz/deploy_meta.sh >/dev/null && echo "[deploy] .deploy_meta regenerated"; \
	  fi; \
	fi

# release: the whole ritual in one command - clean build, test gate, then deploy (H4).
release:
	$(MAKE) clean
	$(MAKE) $(TARGET)
	$(MAKE) test
	$(MAKE) deploy

clean:
	# NOTE: almaz-watchdog is a DEPLOYED artifact (chattr +i, and its absence is a
	# 203/EXEC loop) - clean must never delete it. Use `make deploy` to publish it.
	-rm -rf $(BUILD_DIR)
	-rm -f $(OBJS) $(TEST_TARGET) $(HOLDOUT_TARGET) $(BENCHMARK_TARGET) $(CRUCIBLE_TARGET) almaz_crucible_asan test_*.sqlite* crucible_*.sqlite* test_sample.txt bench_mem.sqlite* .belya_history .almaz_history almaz_crashes.log

gdrive:
	@./scripts/sync_to_gdrive.sh

.PHONY: all test test_asan test-asan test-crucible test-crucible-asan holdout test-holdout benchmark arena clean gdrive deploy release drift prd-lock

# drift-guard
drift:
	python3 tools/drift_check.py

prd-lock:
	python3 tools/drift_check.py --update-lock
