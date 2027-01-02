# CorePilot build. Linux only (uses perf_event_open, pidfd, epoll, signalfd, timerfd).
#
#   make            build corepilot, the burn workload and the unit tests
#   make check      run unit tests
#   make e2e        run the end-to-end checks (PYTHON=... adds the real-library ones)
#   make demo       run a small adaptive sweep with the synthetic workload
#   make release    build the archive of a release in dist/ (see scripts/release.sh)
#   make BUILD=dir  put build output somewhere else (useful on synced folders)

CXX      ?= g++
CXXFLAGS ?= -O2 -g
LDFLAGS  ?=
BUILD    ?= build

ALL_CXXFLAGS := -std=c++20 -Wall -Wextra -Wpedantic -Wshadow -pthread -Isrc -MMD -MP $(CXXFLAGS)

LIB_SRCS  := $(filter-out src/main.cpp,$(wildcard src/*.cpp))
LIB_OBJS  := $(patsubst src/%.cpp,$(BUILD)/obj/%.o,$(LIB_SRCS))
MAIN_OBJ  := $(BUILD)/obj/main.o
TEST_OBJ  := $(BUILD)/obj/tests/unit_tests.o
BURN_OBJ  := $(BUILD)/obj/tools/burn.o

.PHONY: all check e2e demo release clean
all: $(BUILD)/corepilot $(BUILD)/burn $(BUILD)/unit_tests

$(BUILD)/corepilot: $(MAIN_OBJ) $(LIB_OBJS)
	$(CXX) $(ALL_CXXFLAGS) -o $@ $^ $(LDFLAGS)

$(BUILD)/unit_tests: $(TEST_OBJ) $(LIB_OBJS)
	$(CXX) $(ALL_CXXFLAGS) -o $@ $^ $(LDFLAGS)

$(BUILD)/burn: $(BURN_OBJ)
	$(CXX) $(ALL_CXXFLAGS) -fopenmp -o $@ $^ $(LDFLAGS)

$(BUILD)/obj/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

$(BUILD)/obj/tests/%.o: tests/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# The synthetic workload uses OpenMP for its "omp" mode; corepilot itself does not.
$(BUILD)/obj/tools/%.o: tools/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ALL_CXXFLAGS) -fopenmp -c -o $@ $<

check: all
	COREPILOT_TEST_BURN=$(BUILD)/burn $(BUILD)/unit_tests

e2e: all
	BUILD=$(BUILD) bash scripts/e2e.sh

demo: all
	BURN=$(BUILD)/burn $(BUILD)/corepilot sweep --jobs examples/cpu_sweep.json --name demo-cpu

release:
	bash scripts/release.sh

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJS:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_OBJ:.o=.d) $(BURN_OBJ:.o=.d)
