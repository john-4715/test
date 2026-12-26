# Makefile for perf_analyzer（多文件版本）
#
# 源文件：main.cpp options.cpp string_utils.cpp symbol_rules.cpp dataset.cpp input_parser.cpp analyzer.cpp
#         elf_symbolizer.cpp addr_resolver.cpp report_resolver.cpp except_report.cpp
#
# 常用命令：
#   make                    编译（Release）
#   make debug              编译调试版本（-O0 -g，带地址检查）
#   make clean              清理
#   make install            安装到 $(PREFIX)/bin（默认 /usr/local/bin）
#   make report DATA=perf.data SYMFS=$$HOME/symfs_e3 KALLSYMS=kallsyms DURATION=120
#                           一条命令完成：perf script -> 分析报告 -> 火焰图
#
# 交叉编译（一般不需要，分析在主机上进行；不会继承环境变量中的 CROSS_COMPILE）：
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

# ---- report 目标使用的参数 ----
DATA          ?= perf.data
SYMFS         ?= $(HOME)/symfs_e3
KALLSYMS      ?= kallsyms
DURATION      ?= 0
TITLE         ?= ApplicationServices
FLAMEGRAPH    ?= $(HOME)/FlameGraph
PERF          ?= perf
PERF_SCRIPT_FLAGS ?= --force   # 允许读取其他用户的 perf.data（root 下执行时需要）
PERF_SCRIPT_EXTRA ?=           # off-CPU 数据：--show-switch-events
ANALYZER_FLAGS ?=              # off-CPU 数据：--offcpu
FLAME_FLAGS   ?=               # 传给 flamegraph.pl，off-CPU 数据：--colors io --countname us
OUT_DIR       ?= report

# ---- pm_report：PerfMonitor 报告生成器的主机版本（G4 工程 PerfMonitorProcess 的源码）----
PM_SRC        ?= /home/hejr/workspace/facsplat_sw/G4_small/source/PerfMonitorProcess
PM_SRCS       := $(PM_SRC)/BnReport.cpp $(PM_SRC)/BnUtil.cpp
PM_HDRS       := $(wildcard $(PM_SRC)/Bn*.h)

.PHONY: all release debug clean install uninstall report help pm_report

all: release

release: $(BUILD_DIR)/$(TARGET)
	@ln -sf $(BUILD_DIR)/$(TARGET) $(TARGET)
	@echo "编译完成: ./$(TARGET)"

# 链接
$(BUILD_DIR)/$(TARGET): $(OBJS)
	$(CXX) -o $@ $^ $(LDFLAGS)

# 编译：-MMD -MP 自动生成头文件依赖，修改 .h 后只重编相关的 .cpp
$(BUILD_DIR)/%.o: %.cpp | $(BUILD_DIR)
	$(CXX) $(CXXSTD) $(CXXFLAGS) $(WARNFLAGS) -MMD -MP -c -o $@ $<

# 调试版本：单独的目标文件目录，不影响 release 编译结果
DEBUG_FLAGS   := -O0 -g -fsanitize=address,undefined

debug: $(BUILD_DIR)/$(TARGET)_debug
	@echo "调试版本: $(BUILD_DIR)/$(TARGET)_debug"

$(BUILD_DIR)/$(TARGET)_debug: $(DEBUG_OBJS)
	$(CXX) -o $@ $^ -fsanitize=address,undefined $(LDFLAGS)

$(BUILD_DIR)/debug/%.o: %.cpp | $(BUILD_DIR)/debug
	$(CXX) $(CXXSTD) $(DEBUG_FLAGS) $(WARNFLAGS) -MMD -MP -c -o $@ $<

# perf-web 用它给没有 bottleneck_report.md 的 PerfMonitor 结果补生成报告；G4 源码更新后自动重新编译
pm_report: $(BUILD_DIR)/pm_report

$(BUILD_DIR)/pm_report: tools/pm_report.cpp $(PM_SRCS) $(PM_HDRS) | $(BUILD_DIR)
	@test -f $(PM_SRC)/BnReport.cpp || { echo "找不到 PerfMonitor 源码: $(PM_SRC)（make pm_report PM_SRC=<G4_small/source/PerfMonitorProcess>）"; exit 1; }
	$(CXX) -std=gnu++11 $(CXXFLAGS) -w -I$(PM_SRC) -o $@ tools/pm_report.cpp $(PM_SRCS)

$(BUILD_DIR) $(BUILD_DIR)/debug:
	@mkdir -p $@

-include $(DEPS)

# 一键生成：perf script 文本、分析报告、折叠栈和火焰图
report: release
	@test -f "$(DATA)" || { echo "找不到采集数据: $(DATA)"; exit 1; }
	@mkdir -p $(OUT_DIR)
	@echo "[1/3] perf script 解析符号..."
	@KALL=""; [ -f "$(KALLSYMS)" ] && KALL="--kallsyms=$(KALLSYMS)"; \
	 SYM=""; [ -d "$(SYMFS)" ] && SYM="--symfs=$(SYMFS)"; \
	 $(PERF) script $(PERF_SCRIPT_FLAGS) $(PERF_SCRIPT_EXTRA) --show-mmap-events -i $(DATA) $$SYM $$KALL > $(OUT_DIR)/out.perf 2> $(OUT_DIR)/perf_script.log || \
	 { echo "perf script 失败，详见 $(OUT_DIR)/perf_script.log"; exit 1; }
	@echo "[2/3] 生成分析报告..."
	@# --show-mmap-events 提供内存映射，--symfs 让 perf_analyzer 能在符号目录中补解析 perf 没解析出的栈帧
	@SYM=""; [ -d "$(SYMFS)" ] && SYM="--symfs $(SYMFS)"; \
	 ./$(TARGET) $(OUT_DIR)/out.perf --duration $(DURATION) $$SYM $(ANALYZER_FLAGS) \
	    --platform "$(PLATFORM_DESC)" \
	    --folded-out $(OUT_DIR)/out.folded > $(OUT_DIR)/report.md
	@echo "[3/3] 生成火焰图..."
	@if [ -x "$(FLAMEGRAPH)/flamegraph.pl" ]; then \
	    $(FLAMEGRAPH)/flamegraph.pl $(FLAME_FLAGS) --title "$(TITLE)" $(OUT_DIR)/out.folded > $(OUT_DIR)/flame.svg; \
	    echo "火焰图: $(OUT_DIR)/flame.svg"; \
	 else \
	    echo "未找到 $(FLAMEGRAPH)/flamegraph.pl，跳过火焰图（可设置 FLAMEGRAPH=路径）"; \
	 fi
	@echo "分析报告: $(OUT_DIR)/report.md"

install: release
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 $(BUILD_DIR)/$(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET)

clean:
	rm -rf $(BUILD_DIR) $(TARGET)

help:
	@echo "make                 编译"
	@echo "make pm_report       编译 PerfMonitor 报告生成器的主机版本（PM_SRC=<G4 PerfMonitorProcess 目录>）"
	@echo "make debug           编译调试版本"
	@echo "make clean           清理"
	@echo "make install         安装到 $(PREFIX)/bin"
	@echo "make report DATA=perf.data SYMFS=<符号目录> KALLSYMS=<kallsyms> DURATION=<秒>"
	@echo "                     生成 $(OUT_DIR)/report.md 和 $(OUT_DIR)/flame.svg"
