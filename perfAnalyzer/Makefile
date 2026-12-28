# Makefile for perf_analyzer (multi-file version)
#
# Source files: main.cpp options.cpp string_utils.cpp symbol_rules.cpp dataset.cpp input_parser.cpp analyzer.cpp
#         elf_symbolizer.cpp addr_resolver.cpp report_resolver.cpp except_report.cpp
#
# Common commands:
#   make                    build (Release)
#   make debug              build the debug version (-O0 -g, with address checks)
#   make clean              clean up
#   make install            install to $(PREFIX)/bin (default /usr/local/bin)
#   make report DATA=perf.data SYMFS=$$HOME/symfs_e3 KALLSYMS=kallsyms DURATION=120
#                           one command does it all: perf script -> analysis report -> flame graph
#
# Cross compiling (usually not needed, the analysis runs on the host; CROSS_COMPILE from the environment is not inherited):
#   make CROSS_COMPILE=aarch64-linux-gnu- LDFLAGS=-static

TARGET        := perf_analyzer
SRCS          := main.cpp options.cpp string_utils.cpp symbol_rules.cpp \
                 dataset.cpp input_parser.cpp analyzer.cpp elf_symbolizer.cpp \
                 addr_resolver.cpp report_resolver.cpp except_report.cpp
BUILD_DIR     := build
OBJS          := $(addprefix $(BUILD_DIR)/,$(SRCS:.cpp=.o))
DEBUG_OBJS    := $(addprefix $(BUILD_DIR)/debug/,$(SRCS:.cpp=.o))
DEPS          := $(OBJS:.o=.d) $(DEBUG_OBJS:.o=.d)

CROSS_COMPILE :=
CXX           := $(CROSS_COMPILE)g++
CXXSTD        ?= -std=c++17
CXXFLAGS      ?= -O2
WARNFLAGS     := -Wall -Wextra
LDFLAGS       ?=
PREFIX        ?= /usr/local

# ---- parameters used by the report target ----
DATA          ?= perf.data
SYMFS         ?= $(HOME)/symfs_e3
KALLSYMS      ?= kallsyms
DURATION      ?= 0
TITLE         ?= ApplicationServices
FLAMEGRAPH    ?= $(HOME)/FlameGraph
PERF          ?= perf
PERF_SCRIPT_FLAGS ?= --force   # allow reading perf.data of other users (needed when running as root)
PERF_SCRIPT_EXTRA ?=           # off-CPU data: --show-switch-events
ANALYZER_FLAGS ?=              # off-CPU data: --offcpu
FLAME_FLAGS   ?=               # passed to flamegraph.pl, off-CPU data: --colors io --countname us
OUT_DIR       ?= report

# ---- pm_report: host version of the PerfMonitor report generator (source code of PerfMonitorProcess in the G4 project) ----
PM_SRC        ?= /home/hejr/workspace/facsplat_sw/G4_small/source/PerfMonitorProcess
PM_SRCS       := $(PM_SRC)/BnReport.cpp $(PM_SRC)/BnUtil.cpp
PM_HDRS       := $(wildcard $(PM_SRC)/Bn*.h)

.PHONY: all release debug clean install uninstall report help pm_report

all: release

release: $(BUILD_DIR)/$(TARGET)
	@ln -sf $(BUILD_DIR)/$(TARGET) $(TARGET)
	@echo "Build done: ./$(TARGET)"

# Link
$(BUILD_DIR)/$(TARGET): $(OBJS)
	$(CXX) -o $@ $^ $(LDFLAGS)

# Compile: -MMD -MP generate header dependencies automatically, after changing a .h only the related .cpp files are rebuilt
$(BUILD_DIR)/%.o: %.cpp | $(BUILD_DIR)
	$(CXX) $(CXXSTD) $(CXXFLAGS) $(WARNFLAGS) -MMD -MP -c -o $@ $<

# Debug version: separate object file directory, does not affect the release build output
DEBUG_FLAGS   := -O0 -g -fsanitize=address,undefined

debug: $(BUILD_DIR)/$(TARGET)_debug
	@echo "Debug version: $(BUILD_DIR)/$(TARGET)_debug"

$(BUILD_DIR)/$(TARGET)_debug: $(DEBUG_OBJS)
	$(CXX) -o $@ $^ -fsanitize=address,undefined $(LDFLAGS)

$(BUILD_DIR)/debug/%.o: %.cpp | $(BUILD_DIR)/debug
	$(CXX) $(CXXSTD) $(DEBUG_FLAGS) $(WARNFLAGS) -MMD -MP -c -o $@ $<

# perf-web uses it to generate the report for PerfMonitor results without bottleneck_report.md; rebuilt automatically when the G4 source changes
pm_report: $(BUILD_DIR)/pm_report

$(BUILD_DIR)/pm_report: tools/pm_report.cpp $(PM_SRCS) $(PM_HDRS) | $(BUILD_DIR)
	@test -f $(PM_SRC)/BnReport.cpp || { echo "PerfMonitor source not found: $(PM_SRC) (make pm_report PM_SRC=<G4_small/source/PerfMonitorProcess>)"; exit 1; }
	$(CXX) -std=gnu++11 $(CXXFLAGS) -w -I$(PM_SRC) -o $@ tools/pm_report.cpp $(PM_SRCS)

$(BUILD_DIR) $(BUILD_DIR)/debug:
	@mkdir -p $@

-include $(DEPS)

# One step: perf script text, analysis report, folded stacks and flame graph
report: release
	@test -f "$(DATA)" || { echo "Capture data not found: $(DATA)"; exit 1; }
	@mkdir -p $(OUT_DIR)
	@echo "[1/3] perf script resolving symbols..."
	@KALL=""; [ -f "$(KALLSYMS)" ] && KALL="--kallsyms=$(KALLSYMS)"; \
	 SYM=""; [ -d "$(SYMFS)" ] && SYM="--symfs=$(SYMFS)"; \
	 $(PERF) script $(PERF_SCRIPT_FLAGS) $(PERF_SCRIPT_EXTRA) --show-mmap-events -i $(DATA) $$SYM $$KALL > $(OUT_DIR)/out.perf 2> $(OUT_DIR)/perf_script.log || \
	 { echo "perf script failed, see $(OUT_DIR)/perf_script.log"; exit 1; }
	@echo "[2/3] Generating the analysis report..."
	@# --show-mmap-events provides the memory maps, --symfs lets perf_analyzer resolve in the symbol directory the stack frames perf did not resolve
	@SYM=""; [ -d "$(SYMFS)" ] && SYM="--symfs $(SYMFS)"; \
	 ./$(TARGET) $(OUT_DIR)/out.perf --duration $(DURATION) $$SYM $(ANALYZER_FLAGS) \
	    --platform "$(PLATFORM_DESC)" \
	    --folded-out $(OUT_DIR)/out.folded > $(OUT_DIR)/report.md
	@echo "[3/3] Generating the flame graph..."
	@if [ -x "$(FLAMEGRAPH)/flamegraph.pl" ]; then \
	    $(FLAMEGRAPH)/flamegraph.pl $(FLAME_FLAGS) --title "$(TITLE)" $(OUT_DIR)/out.folded > $(OUT_DIR)/flame.svg; \
	    echo "Flame graph: $(OUT_DIR)/flame.svg"; \
	 else \
	    echo "Not found: $(FLAMEGRAPH)/flamegraph.pl, skipping the flame graph (set FLAMEGRAPH=path)"; \
	 fi
	@echo "Analysis report: $(OUT_DIR)/report.md"

install: release
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 $(BUILD_DIR)/$(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET)

clean:
	rm -rf $(BUILD_DIR) $(TARGET)

help:
	@echo "make                 build"
	@echo "make pm_report       build the host version of the PerfMonitor report generator (PM_SRC=<G4 PerfMonitorProcess directory>)"
	@echo "make debug           build the debug version"
	@echo "make clean           clean up"
	@echo "make install         install to $(PREFIX)/bin"
	@echo "make report DATA=perf.data SYMFS=<symbol directory> KALLSYMS=<kallsyms> DURATION=<seconds>"
	@echo "                     generate $(OUT_DIR)/report.md and $(OUT_DIR)/flame.svg"
