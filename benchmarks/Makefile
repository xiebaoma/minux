# 在仓库根目录用 make -f benchmarks/Makefile 构建，复用内核和用户态链接规则。
ARCH ?= riscv
override ARCH_BUILD_DIR := build/benchmarks/$(ARCH)
include Makefile

.PHONY: macos
macos: build/benchmarks/macos/fork_cow_bench

build/benchmarks/macos/fork_cow_bench: benchmarks/fork_cow_bench.c
	@mkdir -p "$(@D)"
	cc -O2 -Wall -Wextra "$<" -o "$@"

ifeq ($(ARCH),x86_64)
X86_ROOT_FILES += bin/fork_cow_bench
$(X86_INITRAMFS): $(X86_ROOTDIR)/bin/fork_cow_bench
BENCH_CC := $(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS)
else
ROOT_FILES += bin/fork_cow_bench
$(BUILD)/initramfs.cpio: $(ROOTDIR)/bin/fork_cow_bench
BENCH_CC := $(CC) $(USER_CFLAGS)
endif

$(ARCH_BUILD_DIR)/user/fork_cow_bench.o: benchmarks/fork_cow_bench.c benchmarks/Makefile $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(BENCH_CC) -c "$<" -o "$@"

-include $(ARCH_BUILD_DIR)/user/fork_cow_bench.d
