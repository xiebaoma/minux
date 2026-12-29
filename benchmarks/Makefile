# 在仓库根目录用 make -f benchmarks/Makefile 构建，复用内核和用户态链接规则。
BENCH ?= fork
ifneq ($(filter vma dentry,$(BENCH)),)
ARCH ?= x86_64
SMOKE ?= 0
ifneq ($(filter-out 0 1,$(SMOKE)),)
$(error SMOKE must be 0 or 1)
endif
else ifneq ($(BENCH),fork)
$(error Unknown BENCH '$(BENCH)')
endif
ARCH ?= riscv
HOST_CC ?= cc
BENCH_DIR := benchmarks/$(BENCH)
override ARCH_BUILD_DIR := build/$(BENCH_DIR)/$(ARCH)
include Makefile

ifeq ($(BENCH),vma)
BENCHMARKS := vma_bench
BENCH_DEPS :=
else ifeq ($(BENCH),dentry)
BENCHMARKS := dentry_bench
BENCH_DEPS :=
else
BENCHMARKS := fork_cow_bench fork_read_bench
ifeq ($(ARCH),x86_64)
BENCHMARKS += fork_layout_bench
endif
BENCH_DEPS := $(BENCH_DIR)/fork_common.h
endif

BENCH_OBJS := $(addprefix $(ARCH_BUILD_DIR)/user/,$(addsuffix .o,$(BENCHMARKS)))
HOST_BENCHMARKS := $(filter-out fork_layout_bench,$(BENCHMARKS))

.PHONY: host macos linux
host: $(addprefix build/$(BENCH_DIR)/host/,$(HOST_BENCHMARKS))
macos: $(addprefix build/$(BENCH_DIR)/macos/,$(HOST_BENCHMARKS))
linux: $(addprefix build/$(BENCH_DIR)/linux/,$(HOST_BENCHMARKS))

build/$(BENCH_DIR)/host/% build/$(BENCH_DIR)/macos/% build/$(BENCH_DIR)/linux/%: $(BENCH_DIR)/%.c $(BENCH_DEPS)
	@mkdir -p "$(@D)"
	$(HOST_CC) -O2 -Wall -Wextra "$<" -o "$@"

ifeq ($(ARCH),x86_64)
X86_ROOT_FILES += $(addprefix bin/,$(BENCHMARKS))
$(X86_INITRAMFS): $(addprefix $(X86_ROOTDIR)/bin/,$(BENCHMARKS))
BENCH_CC := $(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS)
else
ROOT_FILES += $(addprefix bin/,$(BENCHMARKS))
$(BUILD)/initramfs.cpio: $(addprefix $(ROOTDIR)/bin/,$(BENCHMARKS))
BENCH_CC := $(CC) $(USER_CFLAGS)
endif

$(BENCH_OBJS): $(ARCH_BUILD_DIR)/user/%.o: $(BENCH_DIR)/%.c $(BENCH_DEPS) benchmarks/Makefile $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(BENCH_CC) -c "$<" -o "$@"

ifneq ($(filter vma dentry,$(BENCH)),)
ifeq ($(BENCH),vma)
VMAS ?=
BENCH_BIN := vma_bench
BENCH_SIZE_FLAG := $(if $(strip $(VMAS)),--vmas $(strip $(VMAS)))
else
DENTRIES ?=
BENCH_BIN := dentry_bench
BENCH_SIZE_FLAG := $(if $(strip $(DENTRIES)),--dentries $(strip $(DENTRIES)))
endif
BENCH_LOG := $(ARCH_BUILD_DIR)/$(if $(filter 1,$(SMOKE)),smoke.log,serial.log)
HOST_LOG := build/$(BENCH_DIR)/host/$(if $(filter 1,$(SMOKE)),smoke.log,run.log)

.PHONY: check check-host
ifeq ($(ARCH),x86_64)
check: $(UEFI_IMAGE)
	python3 $(BENCH_DIR)/summarize.py $(if $(filter 1,$(SMOKE)),--smoke) $(BENCH_SIZE_FLAG) "$(BENCH_LOG)" \
	    --qemu "$(MAKE)" -s -f benchmarks/Makefile BENCH=$(BENCH) ARCH=x86_64 \
	    X86_QEMU_MEMORY="$(X86_QEMU_MEMORY)" OVMF_DIR="$(OVMF_DIR)" \
	    OVMF_CODE="$(OVMF_CODE)" OVMF_VARS="$(OVMF_VARS)" \
	    X86_QEMU_CONSOLE="-display none -monitor none -serial stdio" run
else
check: $(KERNEL)
	python3 $(BENCH_DIR)/summarize.py $(if $(filter 1,$(SMOKE)),--smoke) $(BENCH_SIZE_FLAG) "$(BENCH_LOG)" \
	    --qemu $(QEMU) $(call qemu_boot,$(KERNEL),) -monitor none -serial stdio
endif

check-host: build/$(BENCH_DIR)/host/$(BENCH_BIN)
	@mkdir -p "$(dir $(HOST_LOG))"
	./build/$(BENCH_DIR)/host/$(BENCH_BIN) $(if $(filter 1,$(SMOKE)),--smoke) $(BENCH_SIZE_FLAG) > "$(HOST_LOG)"
	python3 $(BENCH_DIR)/summarize.py $(if $(filter 1,$(SMOKE)),--smoke) "$(HOST_LOG)"
endif

.PHONY: clean-bench
clean: clean-bench
clean-bench:
	rm -f -- $(BENCH_OBJS) $(BENCH_OBJS:.o=.d)

-include $(BENCH_OBJS:.o=.d)
