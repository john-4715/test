# Makefile - 编译 C++ CGI 程序，输出到 ../www/cgi-bin/
#
#   make                                   编译
#   make clean                             清理
#
# 所有配置都可以在命令行覆盖，例如：
#   make ALLOWED_HOSTS="127.0.0.1 localhost ::1 192.168.0.10"   允许查询其他设备
#   make ALLOW_SET=0                                             关闭 SNMP SET
#   make TRAP_HOST=192.168.0.10 TRAP_PORT=162                    修改 trap 接收方
# 修改配置后会自动重新编译。

CXX       ?= g++
CXXFLAGS  ?= -O2
CXXFLAGS  += -std=c++17 -Wall -Wextra
LDFLAGS   ?=

# ---- 配置 ----
# net-snmp 工具所在目录（lighttpd 运行 CGI 时 PATH 很短，必须写绝对路径）
SNMP_BIN        ?= /usr/bin/net-snmp/bin
# 允许访问的 SNMP 代理地址，空格分隔；设为空表示不限制（不建议：网页会变成任意主机的 SNMP 代理）
ALLOWED_HOSTS   ?= 127.0.0.1 localhost ::1
# 是否允许 SNMP SET（1 允许，0 禁止）
ALLOW_SET       ?= 1
# walk 最多返回的条数
MAX_ROWS        ?= 5000
# 单个 net-snmp 命令的最长执行时间（秒）
CMD_TIMEOUT     ?= 30
# CPU 使用率 trap 的接收方
TRAP_HOST       ?= localhost
TRAP_PORT       ?= 162
TRAP_COMMUNITY  ?= public
# 定时上报 CPU 使用率的间隔（秒），用于 sysinfo.cgi --daemon（systemd 服务 mib-browser-cpu-trap）
REPORT_INTERVAL ?= 60
# trap-recorder 写入的 trap 记录文件（traps.cgi 读取它）
TRAP_LOG        ?= /var/lib/mib-browser/traps.jsonl
# trap-recorder 安装位置（snmptrapd.conf 的 traphandle 指向它）
RECORDER_PATH   ?= /usr/local/lib/mib-browser/trap-recorder
# snmptrapd 配置文件（Trap 查看页面读取它来显示转发地址）
SNMPTRAPD_CONF  ?= $(patsubst %/bin,%/etc/snmptrapd.conf,$(SNMP_BIN))

DEFS = -DSNMP_BIN='"$(SNMP_BIN)"' -DALLOWED_HOSTS='"$(ALLOWED_HOSTS)"' -DALLOW_SET=$(ALLOW_SET) \
       -DMAX_ROWS=$(MAX_ROWS) -DCMD_TIMEOUT=$(CMD_TIMEOUT) \
       -DTRAP_HOST='"$(TRAP_HOST)"' -DTRAP_PORT=$(TRAP_PORT) -DTRAP_COMMUNITY='"$(TRAP_COMMUNITY)"' \
       -DREPORT_INTERVAL=$(REPORT_INTERVAL) \
       -DTRAP_LOG='"$(TRAP_LOG)"' -DRECORDER_PATH='"$(RECORDER_PATH)"' -DSNMPTRAPD_CONF='"$(SNMPTRAPD_CONF)"'

OUT_DIR  = ../www/cgi-bin
# trap-recorder 不放在网页目录里，由 install.sh 安装到 RECORDER_PATH
TARGETS  = $(OUT_DIR)/snmp.cgi $(OUT_DIR)/sysinfo.cgi $(OUT_DIR)/traps.cgi trap-recorder
OBJS     = cgi_common.o snmp.o sysinfo.o traps.o trap_recorder.o

.PHONY: all clean FORCE

all: $(TARGETS)

# 配置变化时也要重新编译：把参数写进 .config，内容变了才更新它的时间戳
.config: FORCE
	@echo '$(DEFS)' | cmp -s - $@ || echo '$(DEFS)' > $@

%.o: %.cpp cgi_common.h .config
	$(CXX) $(CXXFLAGS) $(DEFS) -c -o $@ $<

$(OUT_DIR)/snmp.cgi: snmp.o cgi_common.o
	$(CXX) -o $@ $^ $(LDFLAGS)

$(OUT_DIR)/sysinfo.cgi: sysinfo.o cgi_common.o
	$(CXX) -o $@ $^ $(LDFLAGS) -pthread

$(OUT_DIR)/traps.cgi: traps.o cgi_common.o
	$(CXX) -o $@ $^ $(LDFLAGS)

trap-recorder: trap_recorder.o cgi_common.o
	$(CXX) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGETS) $(OBJS) .config

# 供 install.sh 读取配置，如 make -s print-SNMP_BIN
print-%:
	@echo '$($*)'
