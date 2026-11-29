# Makefile for the EQS sched_ext scheduler + telemetry daemon.
# Needs Linux 6.12+ with CONFIG_SCHED_CLASS_EXT=y, clang, bpftool, libelf, zlib.
# First time after cloning:  git submodule update --init

CLANG   ?= clang
BPFTOOL ?= bpftool
CXX     ?= g++
CXXFLAGS := -g -O2 -Wall -std=c++17
ARCH    := $(shell uname -m | sed 's/x86_64/x86/; s/aarch64/arm64/')

# Build libbpf from the pinned submodule as a static library, and install its
# headers into build/ so both the BPF object and the daemon use the same version.
BUILD   := build
LIBBPF_SRC := $(abspath libbpf/src)
LIBBPF_OBJ := $(abspath $(BUILD)/libbpf.a)
INCLUDES := -I$(BUILD) -I./src/common -I.

all: sched_daemon

$(LIBBPF_SRC)/Makefile:
	@echo "libbpf submodule missing: run 'git submodule update --init'" && false

$(LIBBPF_OBJ): $(LIBBPF_SRC)/Makefile
	$(MAKE) -C $(LIBBPF_SRC) BUILD_STATIC_ONLY=1 \
		OBJDIR=$(abspath $(BUILD)/libbpf) DESTDIR=$(abspath $(BUILD)) \
		INCLUDEDIR= LIBDIR= UAPIDIR= install

# Generate vmlinux.h from the running kernel's BTF (so it matches this kernel's sched_ext)
src/bpf/vmlinux.h:
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@

# Compile BPF C code into object file
eqs.bpf.o: src/bpf/eqs.bpf.c src/common/eqs_types.h src/bpf/vmlinux.h $(LIBBPF_OBJ)
	$(CLANG) -g -O2 -target bpf -D__TARGET_ARCH_$(ARCH) -I./src/bpf $(INCLUDES) -c $< -o $@

# Generate BPF skeleton header
eqs.skel.h: eqs.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

simulator.o: src/daemon/simulator.cpp src/daemon/simulator.h
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

sched_daemon: src/daemon/sched_daemon.cpp eqs.skel.h simulator.o $(LIBBPF_OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ src/daemon/sched_daemon.cpp simulator.o $(LIBBPF_OBJ) -lelf -lz

clean:
	rm -rf $(BUILD) eqs.bpf.o eqs.skel.h simulator.o sched_daemon

.PHONY: all clean
