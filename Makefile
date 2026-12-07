# CS370 plant watering: C17 core. Run on the Pi (gcc 14, aarch64).
#   make        build daemons and CLI into build/bin/
#   make test   build and run unit + integration tests
#   make asan   same tests built with UBSan and run under valgrind memcheck, in build-asan/
#
# Why not -fsanitize=address: the stock Pi kernel is CONFIG_ARM64_VA_BITS=39, and GCC 14's
# ASan runtime needs its allocator at 0x500000000000, which a 39-bit address space can't map
# (fails at startup with "sanitizer_allocator_primary64.h:131"). Valgrind covers the same heap
# errors (overflow, use-after-free, leaks) without depending on the VA size.

CC     = gcc
CFLAGS = -std=c17 -Wall -Wextra -Werror -O2 -g -D_GNU_SOURCE -Isrc $(EXTRA_CFLAGS)
BUILD ?= build
BIN    = $(BUILD)/bin
OBJ    = $(BUILD)/obj

UBSAN_FLAGS = -fsanitize=undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
VALGRIND    = valgrind --quiet --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite,indirect

# Prefix for running each test binary; `make asan` sets it to $(VALGRIND).
RUNNER ?=

COMMON_OBJS = $(OBJ)/src/common/paths.o
STORE_OBJS  = $(OBJ)/src/store/record.o $(OBJ)/src/store/store.o
ENGINE_OBJS = $(OBJ)/src/analysis/engine.o $(OBJ)/src/analysis/history.o \
              $(OBJ)/src/analysis/verify.o $(OBJ)/src/analysis/filters.o
PUMP_OBJS   = $(OBJ)/src/actuator/pump.o $(OBJ)/src/actuator/pump_sim.o
PUMPD_OBJS  = $(OBJ)/src/pumpd/pumpmsg.o $(OBJ)/src/pumpd/client.o
FILTER_OBJS = $(OBJ)/src/analysis/filters.o

PROGS   = $(BIN)/plantctl $(BIN)/sampler $(BIN)/hub $(BIN)/pumpd $(BIN)/supervisor $(BIN)/plantweb
# evaluation helpers: `make eval`, not run by `make test`
EVAL    = $(BIN)/bench_store
TESTS   = $(BIN)/test_smoke $(BIN)/test_record $(BIN)/test_store $(BIN)/test_parse \
          $(BIN)/test_engine $(BIN)/test_filters $(BIN)/test_blocks $(BIN)/test_watering \
          $(BIN)/test_pump $(BIN)/test_verify $(BIN)/test_recovery $(BIN)/test_pumpctl \
          $(BIN)/test_pump_engine $(BIN)/test_pumpmsg $(BIN)/test_water_ack \
          $(BIN)/test_backoff $(BIN)/test_sockready $(BIN)/test_heartbeat \
          $(BIN)/test_procstat $(BIN)/test_deadline $(BIN)/test_pumplink $(BIN)/test_water_end \
          $(BIN)/test_water_tick
HELPERS = $(BIN)/mklog $(BIN)/mkevents $(BIN)/fakeuno $(BIN)/pumpcli $(BIN)/hubmsg $(BIN)/fakehub \
          $(BIN)/mkrecs $(BIN)/webpoke
SCRIPTS = tests/it_plantctl.sh tests/it_pipeline.sh tests/it_plantctl_events.sh tests/it_engine.sh \
          tests/it_pumpd.sh tests/it_plantctl_ack.sh tests/it_supervisor.sh \
          tests/it_hub_heartbeat.sh tests/it_sampler_heartbeat.sh tests/it_plantweb.sh tests/it_stale.sh \
          tests/it_hub_pumpd.sh

.PHONY: all test asan clean eval

all: $(PROGS)

eval: $(EVAL)

# Depend on the Makefile so a flag change rebuilds everything.
# The commit the supervisor is built from, for its "kind=start" soak log line; "unknown" without
# git or outside a checkout. $(OBJ)/gitrev changes only when it does, so a pull rebuilds the
# supervisor and an old object never reports a stale commit.
GIT_REV := $(shell (git rev-parse --short HEAD) 2>/dev/null || echo unknown)
$(OBJ)/gitrev: FORCE
	@mkdir -p $(dir $@)
	@echo '$(GIT_REV)' | cmp -s - $@ || echo '$(GIT_REV)' > $@
$(OBJ)/src/supervisor/supervisor.o: $(OBJ)/gitrev
$(OBJ)/src/supervisor/supervisor.o: CFLAGS += -DGIT_REV='"$(GIT_REV)"'
.PHONY: FORCE
FORCE:

$(OBJ)/%.o: %.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# Every binary links its listed objects; each one just declares its prerequisites below.
$(BIN)/%:
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@

$(BIN)/test_smoke:  $(OBJ)/tests/test_smoke.o
$(BIN)/test_record: $(OBJ)/tests/test_record.o $(STORE_OBJS)
$(BIN)/test_store:  $(OBJ)/tests/test_store.o $(STORE_OBJS)
$(BIN)/bench_store: $(OBJ)/tests/bench_store.o $(STORE_OBJS)
$(BIN)/mklog:       $(OBJ)/tests/mklog.o $(STORE_OBJS)
$(BIN)/mkevents:    $(OBJ)/tests/mkevents.o $(STORE_OBJS)
$(BIN)/fakeuno:     $(OBJ)/tests/fakeuno.o
$(BIN)/mkrecs:      $(OBJ)/tests/mkrecs.o $(STORE_OBJS)
$(BIN)/webpoke:     $(OBJ)/tests/webpoke.o
$(BIN)/hubmsg:      $(OBJ)/tests/hubmsg.o
$(BIN)/fakehub:     $(OBJ)/tests/fakehub.o $(STORE_OBJS)
$(BIN)/plantctl:    $(OBJ)/src/plantctl/plantctl.o $(OBJ)/src/actuator/pump.o $(STORE_OBJS) $(COMMON_OBJS) $(ENGINE_OBJS)
$(BIN)/sampler:     $(OBJ)/src/sampler/sampler.o $(OBJ)/src/sampler/parse.o \
                    $(OBJ)/src/common/heartbeat.o $(COMMON_OBJS)
# The hub's glue to the engine and to pumpd. No relay backend: pumpd is the only relay writer.
HUBGLUE_OBJS = $(OBJ)/src/hub/water.o $(OBJ)/src/hub/pumplink.o $(PUMPD_OBJS) $(OBJ)/src/actuator/pump.o
$(BIN)/hub:         $(OBJ)/src/hub/hub.o $(HUBGLUE_OBJS) $(OBJ)/src/common/heartbeat.o \
                    $(STORE_OBJS) $(COMMON_OBJS) $(ENGINE_OBJS)
$(BIN)/test_parse:  $(OBJ)/tests/test_parse.o $(OBJ)/src/sampler/parse.o
$(BIN)/test_engine: $(OBJ)/tests/test_engine.o $(ENGINE_OBJS)
$(BIN)/test_filters: $(OBJ)/tests/test_filters.o $(FILTER_OBJS)
$(BIN)/test_blocks: $(OBJ)/tests/test_blocks.o $(ENGINE_OBJS)
$(BIN)/test_watering: $(OBJ)/tests/test_watering.o $(ENGINE_OBJS)
$(BIN)/test_pump: $(OBJ)/tests/test_pump.o $(ENGINE_OBJS)
$(BIN)/test_verify: $(OBJ)/tests/test_verify.o $(ENGINE_OBJS)
$(BIN)/test_deadline: $(OBJ)/tests/test_deadline.o $(ENGINE_OBJS)
$(BIN)/test_recovery: $(OBJ)/tests/test_recovery.o $(ENGINE_OBJS)
$(BIN)/test_pumpctl: $(OBJ)/tests/test_pumpctl.o $(PUMP_OBJS)
$(BIN)/test_pump_engine: $(OBJ)/tests/test_pump_engine.o $(ENGINE_OBJS) $(PUMP_OBJS)
$(BIN)/pumpd:       $(OBJ)/src/pumpd/pumpd.o $(OBJ)/src/pumpd/pumpmsg.o $(OBJ)/src/actuator/pump.o \
                    $(OBJ)/src/actuator/pump_simfile.o $(COMMON_OBJS)
$(BIN)/supervisor:  $(OBJ)/src/supervisor/supervisor.o $(OBJ)/src/supervisor/backoff.o \
                    $(OBJ)/src/supervisor/sockready.o $(OBJ)/src/supervisor/procstat.o $(COMMON_OBJS)
$(BIN)/plantweb:    $(OBJ)/src/web/plantweb.o $(OBJ)/src/web/webstate.o $(OBJ)/src/web/webpage.o \
                    $(OBJ)/src/common/heartbeat.o \
                    $(STORE_OBJS) $(COMMON_OBJS) $(ENGINE_OBJS)
$(BIN)/pumpcli:     $(OBJ)/tests/pumpcli.o $(PUMPD_OBJS) $(OBJ)/src/actuator/pump.o
$(BIN)/test_pumpmsg: $(OBJ)/tests/test_pumpmsg.o $(PUMPD_OBJS)
$(BIN)/test_backoff: $(OBJ)/tests/test_backoff.o $(OBJ)/src/supervisor/backoff.o
$(BIN)/test_sockready: $(OBJ)/tests/test_sockready.o $(OBJ)/src/supervisor/sockready.o
$(BIN)/test_procstat: $(OBJ)/tests/test_procstat.o $(OBJ)/src/supervisor/procstat.o
$(BIN)/test_heartbeat: $(OBJ)/tests/test_heartbeat.o $(OBJ)/src/common/heartbeat.o
$(BIN)/test_water_ack: $(OBJ)/tests/test_water_ack.o $(HUBGLUE_OBJS) $(STORE_OBJS) $(COMMON_OBJS) $(ENGINE_OBJS)
$(BIN)/test_pumplink: $(OBJ)/tests/test_pumplink.o $(OBJ)/src/hub/pumplink.o $(PUMPD_OBJS) $(OBJ)/src/actuator/pump.o
$(BIN)/test_water_end: $(OBJ)/tests/test_water_end.o $(ENGINE_OBJS)
$(BIN)/test_water_tick: $(OBJ)/tests/test_water_tick.o $(HUBGLUE_OBJS) $(STORE_OBJS) $(COMMON_OBJS) $(ENGINE_OBJS)

test: all $(TESTS) $(HELPERS)
	@for t in $(TESTS); do echo "== $(RUNNER) $$t"; $(RUNNER) $$t || exit 1; done
	@for s in $(SCRIPTS); do echo "== $$s"; BIN=$(BIN) RUNNER="$(RUNNER)" sh $$s || exit 1; done
	@echo "ALL TESTS PASSED ($(BUILD))"

asan:
	@command -v valgrind >/dev/null || { echo "valgrind not installed: sudo apt install valgrind"; exit 1; }
	$(MAKE) BUILD=build-asan EXTRA_CFLAGS="$(UBSAN_FLAGS)" RUNNER="$(VALGRIND)" test

clean:
	rm -rf build build-asan

-include $(wildcard $(OBJ)/*/*.d $(OBJ)/*/*/*.d)
