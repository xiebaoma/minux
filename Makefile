# Minux 构建脚本

ARCH ?= riscv
CONFIG_HZ ?= 100
MINUX_WINDOWS_BUILD ?= 0
.DEFAULT_GOAL := all
ARCH_DIR := arch/$(ARCH)
ARCH_CONFIG := $(ARCH_DIR)/Makefile
FS_DIRS := fs fs/ramfs fs/proc fs/ext2
USER_COMMANDS := hello echo cat pwd ls sh wc cksum mkdir rm cp mv head tail grep tee vim clear free uptime ps ping udpcat poweroff reboot
LIBC_SOURCES := errno sys ctype string stdlib libgen regex malloc env dirent signal write_all stdio exit
ifeq ($(filter $(ARCH_CONFIG),$(wildcard arch/*/Makefile)),)
$(error Unsupported ARCH '$(ARCH)': missing $(ARCH_CONFIG))
endif
include $(ARCH_CONFIG)

# The x86-64 loader and early kernel have their own build rules.
ifneq ($(ARCH),x86_64)
CC      := $(CROSS_COMPILE)gcc
LD      := $(CROSS_COMPILE)ld
AR      := $(CROSS_COMPILE)ar
OBJDUMP := $(CROSS_COMPILE)objdump
CPIO_CREATE ?= cpio -o -H newc

# TEST=1：把 tests/ 下的自测编进内核（`make test` 会自动设置）。
# 测试版和正式版的目标文件放在不同目录，避免互相混用。
TEST    ?= 0
TEST_BUILD := $(ARCH_BUILD_DIR)/test
ifeq ($(TEST),1)
BUILD   := $(TEST_BUILD)
else
BUILD   := $(ARCH_BUILD_DIR)
endif
KERNEL  := $(BUILD)/minux.elf
KERNEL_CONFIG_HEADER := $(BUILD)/include/generated/autoconf.h

# 固定 C 标准为 gnu11（与 Linux 相同）。GCC 15+ 默认 C23，
# 那里 bool/true/false 是关键字，会与 types.h 的定义冲突。
FREESTANDING_CFLAGS := -std=gnu11 -Wall -Wextra -O2 -g $(ARCH_CFLAGS) \
           -ffreestanding -fno-builtin -nostdlib \
           -fno-stack-protector -fno-pie -fno-omit-frame-pointer -MMD -MP
CFLAGS := $(FREESTANDING_CFLAGS) $(ARCH_KERNEL_CFLAGS) -Iinclude -I$(ARCH_DIR)/include -I$(BUILD)/include
USER_CFLAGS := $(FREESTANDING_CFLAGS) $(ARCH_USER_CFLAGS) -nostdinc -Iuser/libc/include -Iinclude/uapi
LDFLAGS := -T $(KERNEL_LDSCRIPT) -nostdlib $(ARCH_LDFLAGS)
USER_LDFLAGS := -T $(USER_LDSCRIPT) $(ARCH_LDFLAGS) -s

# 自动收集这些目录下的源文件：新建 .c 文件后无需改 Makefile。
# 链接顺序无所谓：_start 位于 .text.entry 段，链接脚本保证它排在最前。
SRC_DIRS := $(ARCH_DIR) init lib kernel mm $(FS_DIRS) block net drivers/tty $(ARCH_DRIVER_DIRS)
SRCS := $(foreach d,$(SRC_DIRS),$(wildcard $(d)/*.c $(d)/*.S))
ifeq ($(TEST),1)
SRCS     += $(wildcard tests/*.c) $(ARCH_TEST_SRCS)
CFLAGS   += -DCONFIG_SELFTEST
endif
OBJS := $(patsubst %,$(BUILD)/%.o,$(basename $(SRCS)))

# 架构自测与通用自测共享断言和用户探针的数据布局。
$(BUILD)/$(ARCH_DIR)/tests/%.o: CPPFLAGS += -Itests

BLOCK_FIXTURE := $(BUILD)/block-test.img
EXT2_DISK := $(BUILD)/disk.ext2
DISK ?= $(EXT2_DISK)
COMMA := ,
NET ?= 0
PCAP ?=
UDP_PORT ?=
BOOTARGS ?=
PCAP_FILE := $(strip $(PCAP))
NET_ENABLED := $(or $(filter 1,$(NET)),$(PCAP_FILE),$(strip $(UDP_PORT)))
QEMU_PCAP_ARG = $(subst $(COMMA),$(COMMA)$(COMMA),$(PCAP_FILE))
BOOT_DISK_PREREQ ?= $(DISK)
QEMUFLAGS := $(call qemu_boot,$(KERNEL),$(DISK)) \
             $(if $(strip $(BOOTARGS)),-append "$(BOOTARGS)") \
             $(if $(NET_ENABLED),$(call qemu_net,$(strip $(UDP_PORT)))) \
             $(if $(PCAP_FILE),$(call qemu_pcap,$(QEMU_PCAP_ARG)))
ifneq ($(PCAP_FILE),)
PREPARE_PCAP = @mkdir -p "$(dir $(PCAP_FILE))"
endif
PIPE_TEST_OBJ := $(BUILD)/$(ARCH_PIPE_TEST_SRC:.c=.o)

.PHONY: all run test test-network test-ext2-persistence debug dump clean

ifeq ($(TEST),1)
USER_INIT := $(BUILD)/$(ARCH_TEST_INIT_SRC:.S=.elf)
DISK_CHILD := $(BUILD)/$(ARCH_CHILD_SRC:.S=.elf)
BLKDEBUG_CONF := $(BUILD)/blkdebug.conf
else
USER_INIT := $(BUILD)/$(ARCH_INIT_SRC:.S=.elf)
endif

all: $(KERNEL) $(EXT2_DISK) $(BLKDEBUG_CONF)

ifeq ($(TEST),1)
$(EXT2_DISK): $(DISK_CHILD) tools/mkext2.py $(BLOCK_FIXTURE)
	python3 tools/mkext2.py $@ $< --sector-fixture $(BLOCK_FIXTURE)

$(BUILD)/tests/user/child-alt.o: $(ARCH_CHILD_SRC) Makefile $(ARCH_CONFIG)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DCHILD_EXIT_CODE=73 -c $< -o $@

$(BUILD)/disk-alt.ext2: $(BUILD)/tests/user/child-alt.elf tools/mkext2.py $(BLOCK_FIXTURE)
	python3 tools/mkext2.py $@ $< --sector-fixture $(BLOCK_FIXTURE)

$(BLOCK_FIXTURE): tools/mkblockimage.py
	@mkdir -p $(dir $@)
	python3 $< $@.tmp
	mv $@.tmp $@

$(BUILD)/blkdebug.conf: Makefile
	@mkdir -p $(dir $@)
	printf '[inject-error]\nevent = "none"\niotype = "write"\nerrno = "5"\nsector = "4"\n' > $@.tmp
	mv $@.tmp $@

else
# 普通数据盘只在首次构建时创建，后续启动复用已有文件。
ifeq ($(MINUX_WINDOWS_BUILD),1)
MINUX_PYTHON ?= python.exe
BOOT_DISK := build/disk.ext2
else
MINUX_PYTHON ?= python3
BOOT_DISK := $(EXT2_DISK)
endif
$(BOOT_DISK): | tools/mkbootdisk.py
	"$(MINUX_PYTHON)" tools/mkbootdisk.py $@
endif

# 构建带自测的内核，在 QEMU 中验证内核自测和 UART/PLIC 中断
TEST_STAGE = sh tests/run_stage.sh
QUIET_TEST = $(if $(filter 1,$(V)),,@)
SERIAL_CHECK = $(QUIET_TEST)python3 -B $(SERIAL_TEST) --virtio-net --hz $(CONFIG_HZ) $(if $(filter 1,$(V)),,--quiet)
NETWORK_CHECK = $(QUIET_TEST)python3 -B tests/test_qemu_network.py $(if $(filter 1,$(V)),--verbose) \
	$(if $(PCAP_FILE),--pcap "$(PCAP_FILE)") \
	--disk "$(TEST_BUILD)/disk.ext2" $(QEMU) $(call qemu_boot,$(TEST_BUILD)/minux.elf,{image}) \
	-monitor none -serial stdio
EXT2_PERSISTENCE_CHECK = $(QUIET_TEST)python3 -B tools/test_ext2_persistence.py \
	$(if $(filter 1,$(V)),--verbose) "$(TEST_BUILD)/disk.ext2" \
	$(QEMU) $(call qemu_boot,$(TEST_BUILD)/minux.elf,{image}) -monitor none -serial stdio
test:
	@MAKE="$(MAKE)" $(TEST_STAGE) "architecture checks" python3 tests/test_build_arch.py
	@$(TEST_STAGE) "test image build" $(MAKE) TEST=1 all $(TEST_BUILD)/disk-alt.ext2
	$(QUIET_TEST)cp $(TEST_BUILD)/disk.ext2 $(TEST_BUILD)/disk-run.ext2
	$(QUIET_TEST)cp $(TEST_BUILD)/block-test.img $(TEST_BUILD)/block-err.img
	$(SERIAL_CHECK) --disk disk.ext2 --origin $(TEST_BUILD)/disk.ext2 --image $(TEST_BUILD)/disk-run.ext2 42 $(QEMU) $(call qemu_boot,$(TEST_BUILD)/minux.elf,$(TEST_BUILD)/disk-run.ext2) $(QEMU_TEST_FLAGS)
	$(QUIET_TEST)cp $(TEST_BUILD)/disk-alt.ext2 $(TEST_BUILD)/disk-alt-run.ext2
	$(QUIET_TEST)cp $(TEST_BUILD)/block-test.img $(TEST_BUILD)/block-err.img
	$(SERIAL_CHECK) --disk disk-alt.ext2 --origin $(TEST_BUILD)/disk-alt.ext2 --image $(TEST_BUILD)/disk-alt-run.ext2 73 $(QEMU) $(call qemu_boot,$(TEST_BUILD)/minux.elf,$(TEST_BUILD)/disk-alt-run.ext2) $(QEMU_TEST_FLAGS)
	$(NETWORK_CHECK)
	$(EXT2_PERSISTENCE_CHECK)

test-network:
	@$(TEST_STAGE) "test image build" $(MAKE) TEST=1 $(TEST_BUILD)/minux.elf $(TEST_BUILD)/disk.ext2
	$(NETWORK_CHECK)

test-ext2-persistence:
	@$(TEST_STAGE) "test image build" $(MAKE) TEST=1 $(TEST_BUILD)/minux.elf $(TEST_BUILD)/disk.ext2
	$(EXT2_PERSISTENCE_CHECK)

$(KERNEL): $(OBJS) $(KERNEL_LDSCRIPT)
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

# 用户 ELF 独立链接，保留程序头供内核加载，省去内嵌调试信息。
$(BUILD)/%.elf: $(BUILD)/%.o $(USER_LDSCRIPT)
	$(LD) $(USER_LDFLAGS) -o $@ $<

# 只打包清单中的文件；先写临时文件，避免失败后复用半个归档。
ROOTDIR := $(BUILD)/rootfs
ROOT_FILES := init $(addprefix bin/,$(USER_COMMANDS))
ROOT_DIRS := bin tmp dev disk proc
ifeq ($(TEST),1)
ROOT_FILES += disk/bin/child test/truncated test/pipes test/commands test/mmap test/dirs test/signals test/sh
ROOT_FILES += test/cksum test/libc test/tools test/time test/rusage test/poll test/proc test/ps-race test/udp test/icmp
ROOT_FILES += test/udp-network
ROOT_DIRS += disk/bin test
endif

$(ROOTDIR)/init: $(USER_INIT)
	@mkdir -p $(dir $@)
	cp $< $@

ifeq ($(TEST),1)
# 无盘自测使用内嵌副本；挂载测试盘后由盘上的同路径程序接管。
$(ROOTDIR)/disk/bin/child: $(DISK_CHILD)
	@mkdir -p $(dir $@)
	cp $< $@
endif

USER_LIBDIR := $(BUILD)/user/libc
USER_CRT := $(BUILD)/$(ARCH_CRT_SRC:.S=.o)
USER_SYSCALLS := $(BUILD)/$(ARCH_SYSCALLS_SRC:.S=.o)
USER_OBJS := $(addprefix $(BUILD)/user/,$(addsuffix .o,$(USER_COMMANDS)))
USER_OBJS += $(BUILD)/user/sh_edit.o $(BUILD)/user/sh_parse.o $(BUILD)/user/sh_complete.o
USER_TEST_LIBC_OBJS := $(BUILD)/tests/user/commands.o $(BUILD)/tests/user/mmap.o \
                       $(BUILD)/tests/user/dirs.o $(BUILD)/tests/user/signals.o \
                       $(BUILD)/tests/user/cksum.o $(BUILD)/tests/user/libc.o \
                       $(BUILD)/tests/user/tools.o $(BUILD)/tests/user/time.o \
                       $(BUILD)/tests/user/rusage.o \
                       $(BUILD)/tests/user/poll.o $(BUILD)/tests/user/proc.o \
                       $(BUILD)/tests/user/ps_race.o $(BUILD)/tests/user/udp.o $(BUILD)/tests/user/icmp.o \
                       $(BUILD)/tests/user/udp-network.o
LIBC_OBJS := $(USER_SYSCALLS) $(addprefix $(USER_LIBDIR)/,$(addsuffix .o,$(LIBC_SOURCES)))

$(USER_OBJS) $(USER_CRT) $(LIBC_OBJS) $(USER_TEST_LIBC_OBJS): CFLAGS := $(USER_CFLAGS)
$(USER_SYSCALLS) $(USER_LIBDIR)/sys.o $(USER_LIBDIR)/signal.o: CPPFLAGS += -I$(ARCH_DIR)/include
$(BUILD)/tests/user/sh_fork.o: CFLAGS := $(USER_CFLAGS)

$(USER_LIBDIR)/libc.a: $(LIBC_OBJS)
	rm -f $@
	$(AR) rcs $@ $^

$(ROOTDIR)/bin/sh: $(BUILD)/user/sh_edit.o
$(ROOTDIR)/bin/sh $(ROOTDIR)/test/commands: $(BUILD)/user/sh_parse.o $(BUILD)/user/sh_complete.o
$(ROOTDIR)/test/commands: USER_LDFLAGS += --wrap=write

# 在第二次 fork 处精确重现建组中断或启动失败，运行同一份 shell 执行器。
$(ROOTDIR)/test/sh: $(USER_CRT) $(BUILD)/user/sh.o $(BUILD)/user/sh_edit.o $(BUILD)/user/sh_parse.o $(BUILD)/user/sh_complete.o $(BUILD)/tests/user/sh_fork.o $(USER_LIBDIR)/libc.a $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) --wrap=fork -o $@ $(filter %.o,$^) $(USER_LIBDIR)/libc.a

$(ROOTDIR)/bin/%: $(USER_CRT) $(BUILD)/user/%.o $(USER_LIBDIR)/libc.a $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(filter %.o,$^) $(USER_LIBDIR)/libc.a

$(ROOTDIR)/test/commands $(ROOTDIR)/test/mmap $(ROOTDIR)/test/dirs $(ROOTDIR)/test/signals \
$(ROOTDIR)/test/libc $(ROOTDIR)/test/tools $(ROOTDIR)/test/time $(ROOTDIR)/test/rusage $(ROOTDIR)/test/poll \
$(ROOTDIR)/test/proc $(ROOTDIR)/test/udp $(ROOTDIR)/test/icmp $(ROOTDIR)/test/udp-network: \
$(ROOTDIR)/test/%: $(USER_CRT) $(BUILD)/tests/user/%.o $(USER_LIBDIR)/libc.a $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(filter %.o,$^) $(USER_LIBDIR)/libc.a

$(ROOTDIR)/test/cksum: $(USER_CRT) $(BUILD)/user/cksum.o $(BUILD)/tests/user/cksum.o $(USER_LIBDIR)/libc.a $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) --wrap=main --wrap=write -o $@ $(filter %.o,$^) $(USER_LIBDIR)/libc.a

$(ROOTDIR)/test/ps-race: $(USER_CRT) $(BUILD)/user/ps.o $(BUILD)/tests/user/ps_race.o $(USER_LIBDIR)/libc.a $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) --wrap=main --wrap=openat -o $@ $(filter %.o,$^) $(USER_LIBDIR)/libc.a

$(ROOTDIR)/test/pipes: $(PIPE_TEST_OBJ) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $<

$(ROOTDIR)/test/truncated: $(USER_INIT)
	@mkdir -p $(dir $@)
	head -c 4 $< > $@

$(BUILD)/initramfs.cpio: $(addprefix $(ROOTDIR)/,$(ROOT_FILES)) Makefile
	@mkdir -p $(addprefix $(ROOTDIR)/,$(ROOT_DIRS))
	cd $(ROOTDIR) && printf '%s\n' $(ROOT_DIRS) $(ROOT_FILES) | $(CPIO_CREATE) > ../initramfs.cpio.tmp
	mv $@.tmp $@

$(BUILD)/init/images.o: $(BUILD)/initramfs.cpio
$(BUILD)/init/images.o: CPPFLAGS += -DINITRAMFS='"$(BUILD)/initramfs.cpio"'

$(BUILD)/%.o: %.c Makefile $(ARCH_CONFIG)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S Makefile $(ARCH_CONFIG)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJS): $(KERNEL_CONFIG_HEADER)

ifeq ($(OS):$(MINUX_WINDOWS_BUILD),Windows_NT:0)
run:
	@cmd.exe /d /c "tools\windows.cmd"
else
run: $(KERNEL) $(BOOT_DISK_PREREQ)
	$(PREPARE_PCAP)
	$(QEMU) $(QEMUFLAGS)
endif

# 启动后暂停，等待 GDB 连接 localhost:1234
debug: $(KERNEL) $(BOOT_DISK_PREREQ)
	$(PREPARE_PCAP)
	$(QEMU) $(QEMUFLAGS) $(QEMU_DEBUG_FLAGS)

dump: $(KERNEL)
	$(OBJDUMP) -d $(KERNEL) > $(BUILD)/minux.asm
	@echo "反汇编已写入 $(BUILD)/minux.asm"

clean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d) $(USER_INIT:.elf=.d) $(DISK_CHILD:.elf=.d) $(DISK_CHILD:.elf=-alt.d) $(PIPE_TEST_OBJ:.o=.d)
-include $(USER_OBJS:.o=.d) $(USER_CRT:.o=.d) $(LIBC_OBJS:.o=.d) $(USER_TEST_LIBC_OBJS:.o=.d)
-include $(BUILD)/tests/user/sh_fork.d
.SECONDARY: $(USER_INIT:.elf=.o) $(DISK_CHILD:.elf=.o)
endif

# 生成当前内核的编译期配置；只有内容变化时才更新时间戳，供增量构建使用。
.PHONY: FORCE
FORCE:

$(KERNEL_CONFIG_HEADER): FORCE
	@case '$(CONFIG_HZ)' in \
	    [1-9]|[1-9][0-9]|[1-9][0-9][0-9]|1000) ;; \
	    *) echo "CONFIG_HZ must be an integer from 1 to 1000" >&2; exit 1 ;; \
	esac
	@mkdir -p "$(@D)"
	@printf '#define CONFIG_HZ %sU\n' '$(CONFIG_HZ)' > "$@.tmp"
	@if cmp -s "$@.tmp" "$@"; then rm -f "$@.tmp"; else mv "$@.tmp" "$@"; fi
