# Makefile - build the C++ CGI programs into ../www/cgi-bin/
#
#   make                         build
#   make clean                   clean
#
# Settings can be overridden on the command line, e.g.: make MAX_UPLOAD_MB=2048
# Changing a setting triggers a rebuild automatically.

CXX       ?= g++
CXXFLAGS  ?= -O2
CXXFLAGS  += -std=c++17 -Wall -Wextra
LDFLAGS   ?=

# ---- Settings ----
# Directory for uploaded files and job results (created by install.sh, owned by www-data; the worker writes through the www-data group)
DATA_DIR       ?= /var/lib/perf-web
# Maximum upload size (MB)
MAX_UPLOAD_MB  ?= 1024
# Maximum size of the symbol table package (the <rootfs>.syms.tar.gz built by G4, usually a few MB) (MB)
MAX_SYMFS_MB   ?= 256

DEFS = -DDATA_DIR='"$(DATA_DIR)"' -DMAX_UPLOAD_MB=$(MAX_UPLOAD_MB) -DMAX_SYMFS_MB=$(MAX_SYMFS_MB)

OUT_DIR  = ../www/cgi-bin
TARGETS  = $(OUT_DIR)/upload.cgi $(OUT_DIR)/jobs.cgi $(OUT_DIR)/symfs.cgi
OBJS     = cgi_common.o perfweb.o upload.o jobs.o symfs.o

.PHONY: all clean FORCE

all: $(TARGETS)

# Rebuild when the settings change too: write the parameters to .config, and update its timestamp only when the content changes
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

# Lets install.sh read settings, e.g. make -s print-DATA_DIR
print-%:
	@echo '$($*)'
