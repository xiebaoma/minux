# 在仓库根目录用 make -f benchmarks/Makefile 构建，复用内核和用户态链接规则。
ARCH ?= riscv
BENCH_DIR := benchmarks/fork
override ARCH_BUILD_DIR := build/$(BENCH_DIR)/$(ARCH)
include Makefile

BENCHMARKS := fork_cow_bench fork_read_bench
ifeq ($(ARCH),x86_64)
BENCHMARKS += fork_layout_bench
endif
BENCH_OBJS := $(addprefix $(ARCH_BUILD_DIR)/user/,$(addsuffix .o,$(BENCHMARKS)))
.PHONY: macos
macos: $(addprefix build/$(BENCH_DIR)/macos/,$(filter-out fork_layout_bench,$(BENCHMARKS)))

build/$(BENCH_DIR)/macos/%: $(BENCH_DIR)/%.c $(BENCH_DIR)/fork_common.h
	@mkdir -p "$(@D)"
	cc -O2 -Wall -Wextra "$<" -o "$@"

ifeq ($(ARCH),x86_64)
X86_ROOT_FILES += $(addprefix bin/,$(BENCHMARKS))
$(X86_INITRAMFS): $(addprefix $(X86_ROOTDIR)/bin/,$(BENCHMARKS))
BENCH_CC := $(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS)
else
ROOT_FILES += $(addprefix bin/,$(BENCHMARKS))
$(BUILD)/initramfs.cpio: $(addprefix $(ROOTDIR)/bin/,$(BENCHMARKS))
BENCH_CC := $(CC) $(USER_CFLAGS)
endif

$(BENCH_OBJS): $(ARCH_BUILD_DIR)/user/%.o: $(BENCH_DIR)/%.c $(BENCH_DIR)/fork_common.h benchmarks/Makefile $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(BENCH_CC) -c "$<" -o "$@"

-include $(BENCH_OBJS:.o=.d)
