# Makefile - 编译 C++ CGI 程序，输出到 ../www/cgi-bin/
#
#   make                         编译
#   make clean                   清理
#
# 配置可以在命令行覆盖，例如：make MAX_UPLOAD_MB=2048
# 修改配置后会自动重新编译。

CXX       ?= g++
CXXFLAGS  ?= -O2
CXXFLAGS  += -std=c++17 -Wall -Wextra
LDFLAGS   ?=

# ---- 配置 ----
# 上传文件、任务结果所在目录（install.sh 创建，属主 www-data，worker 通过 www-data 组写入）
DATA_DIR       ?= /var/lib/perf-web
# 上传文件大小上限（MB）
MAX_UPLOAD_MB  ?= 1024
# 符号表包（G4 编译生成的 <rootfs>.syms.tar.gz，通常几 MB）大小上限（MB）
MAX_SYMFS_MB   ?= 256

DEFS = -DDATA_DIR='"$(DATA_DIR)"' -DMAX_UPLOAD_MB=$(MAX_UPLOAD_MB) -DMAX_SYMFS_MB=$(MAX_SYMFS_MB)

OUT_DIR  = ../www/cgi-bin
TARGETS  = $(OUT_DIR)/upload.cgi $(OUT_DIR)/jobs.cgi $(OUT_DIR)/symfs.cgi
OBJS     = cgi_common.o perfweb.o upload.o jobs.o symfs.o

.PHONY: all clean FORCE

all: $(TARGETS)

# 配置变化时也要重新编译：把参数写进 .config，内容变了才更新它的时间戳
.config: FORCE
	@echo '$(DEFS)' | cmp -s - $@ || echo '$(DEFS)' > $@

%.o: %.cpp cgi_common.h perfweb.h .config
	$(CXX) $(CXXFLAGS) $(DEFS) -c -o $@ $<

$(OUT_DIR):
	mkdir -p $@

$(OUT_DIR)/upload.cgi: upload.o perfweb.o cgi_common.o | $(OUT_DIR)
	$(CXX) -o $@ $^ $(LDFLAGS)

$(OUT_DIR)/jobs.cgi: jobs.o perfweb.o cgi_common.o | $(OUT_DIR)
	$(CXX) -o $@ $^ $(LDFLAGS)

$(OUT_DIR)/symfs.cgi: symfs.o perfweb.o cgi_common.o | $(OUT_DIR)
	$(CXX) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGETS) $(OBJS) .config

# 供 install.sh 读取配置，如 make -s print-DATA_DIR
print-%:
	@echo '$($*)'
