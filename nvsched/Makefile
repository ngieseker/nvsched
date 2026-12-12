# nvsched build.
#
# Host:   make                 (needs clang, bpftool, libbpf-devel)
# Tools:  make tools           (slotdump/slotpoke only; plain C, no BPF deps)
#
# The sched_ext headers come from the kernel tree's tools/sched_ext/include,
# matching the running kernel: ../third_party/linux-<major.minor> (7.0 guest,
# 7.3 host). Point SCX_INC elsewhere if needed.

CLANG    ?= clang
CC       ?= gcc
BPFTOOL  ?= bpftool
KVER     := $(shell uname -r | cut -d. -f1,2)
SCX_INC  ?= $(abspath ../third_party/linux-$(KVER)/tools/sched_ext/include)
VMLINUX_BTF ?= /sys/kernel/btf/vmlinux
OUT      ?= build
ARCH     := $(shell uname -m | sed -e 's/x86_64/x86/' -e 's/aarch64/arm64/')

# Clang's own system include dirs, for asm/types.h & co. under -target bpf.
SYS_INCS := $(shell $(CLANG) -v -E - </dev/null 2>&1 \
	| sed -n '/<...> search starts here:/,/End of search list./{ s| \(/.*\)|-idirafter \1|p }')

# v7.1 changed scx_bpf_dsq_move_to_local(dsq) -> (dsq, enq_flags) in compat.bpf.h.
SCX_MTL_FLAGS := $(shell grep -qs 'scx_bpf_dsq_move_to_local(dsq_id, enq_flags)' $(SCX_INC)/scx/compat.bpf.h && echo 1 || echo 0)

BPF_CFLAGS := -DSCX_MTL_FLAGS=$(SCX_MTL_FLAGS) -g -O2 -target bpf -mcpu=v3 -D__TARGET_ARCH_$(ARCH) -mlittle-endian \
	-I$(OUT) -Iinclude -I$(SCX_INC) -I$(SCX_INC)/bpf-compat $(SYS_INCS) \
	-Wall -Wno-compare-distinct-pointer-types -Wno-microsoft-anon-tag -fms-extensions

CFLAGS   ?= -g -O2
CFLAGS   += -Wall -I$(OUT) -Iinclude -Itools -I$(SCX_INC)
LDLIBS_BPF := -lbpf -lelf -lz

TOOLS    := $(OUT)/slotdump $(OUT)/slotpoke $(OUT)/fakevcpu $(OUT)/spin $(OUT)/wakelat $(OUT)/burn
HOST     := $(OUT)/host_agent
GUEST    := $(OUT)/guest_agent

.PHONY: all host guest tools clean
all: host guest tools
host: $(HOST)
guest: $(GUEST)
tools: $(TOOLS)

$(OUT):
	mkdir -p $@

$(SCX_INC)/scx/common.bpf.h:
	$(error no sched_ext headers for kernel $(KVER) at $(SCX_INC); fetch tools/sched_ext of v$(KVER) into ../third_party/linux-$(KVER))

$(OUT)/vmlinux.h: | $(OUT)
	$(BPFTOOL) btf dump file $(VMLINUX_BTF) format c > $@

$(OUT)/%.bpf.o: bpf/%.bpf.c bpf/prio_core.bpf.h $(OUT)/vmlinux.h include/nvsched_shm.h include/nvsched_stats.h $(SCX_INC)/scx/common.bpf.h | $(OUT)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

$(OUT)/%.bpf.skel.h: $(OUT)/%.bpf.o
	$(BPFTOOL) gen object $(OUT)/$*.linked.o $<
	$(BPFTOOL) gen skeleton $(OUT)/$*.linked.o name $* > $@

$(OUT)/host_agent: src/host_agent.c src/waitstats.h $(OUT)/nvsched_host.bpf.skel.h include/nvsched_shm.h
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS_BPF)

$(OUT)/guest_agent: src/guest_agent.c src/waitstats.h $(OUT)/nvsched_guest.bpf.skel.h include/nvsched_shm.h tools/region.h
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS_BPF)

# Scaling test tool: reads host_agent's .bss map, so it needs the host skeleton and libbpf.
$(OUT)/slotchurn: tools/slotchurn.c tools/region.h include/nvsched_shm.h $(OUT)/nvsched_host.bpf.skel.h
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS_BPF) -lpthread

$(OUT)/%: tools/%.c tools/region.h include/nvsched_shm.h | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/%: bench/%.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -rf $(OUT)
