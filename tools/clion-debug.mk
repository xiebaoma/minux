# 调试版使用独立的内核和磁盘镜像。
override ARCH_BUILD_DIR := build/debug
include Makefile

CFLAGS := $(filter-out -O2,$(CFLAGS)) -Og
QEMU_DEBUG_FLAGS := -gdb tcp:127.0.0.1:1234 -S

$(OBJS): tools/clion-debug.mk

SYMBOL_DIR := $(BUILD)/symbols
SYMBOL_PROGRAMS := $(USER_COMMANDS) init child
PROGRAM ?= $(SYMBOL_PROGRAMS)

.PHONY: user-symbols ls-symbols
# 复用 initramfs 的链接规则，让调试 ELF 与客体里的程序使用相同地址。
user-symbols:
	$(if $(strip $(PROGRAM)),,$(error PROGRAM must name a Minux user program))
	$(if $(filter-out $(SYMBOL_PROGRAMS),$(PROGRAM)),$(error Unknown Minux user program: $(filter-out $(SYMBOL_PROGRAMS),$(PROGRAM))))
	$(MAKE) -f tools/clion-debug.mk ROOTDIR="$(SYMBOL_DIR)" \
		USER_LDFLAGS="$(filter-out -s,$(USER_LDFLAGS))" \
		$(addprefix $(SYMBOL_DIR)/bin/,$(filter $(USER_COMMANDS),$(PROGRAM))) \
		$(addprefix $(SYMBOL_DIR)/,$(addsuffix .elf,$(filter init child,$(PROGRAM))))

ls-symbols:
	$(MAKE) -f tools/clion-debug.mk user-symbols PROGRAM=ls
	ln -sf bin/ls $(SYMBOL_DIR)/ls.elf

$(SYMBOL_DIR)/init.elf: $(USER_INIT:.elf=.o)
$(SYMBOL_DIR)/child.elf: $(DISK_CHILD:.elf=.o)
$(SYMBOL_DIR)/init.elf $(SYMBOL_DIR)/child.elf: $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(filter-out -s,$(USER_LDFLAGS)) -o $@ $(filter %.o,$^)
