ARCH_BUILD_DIR := build-x86_64
KERNEL_CONFIG_HEADER := $(ARCH_BUILD_DIR)/include/generated/autoconf.h
UEFI_CC ?= clang
UEFI_LD ?= zig lld-link
X86_CC ?= clang
X86_LD ?= zig ld.lld
X86_AR ?= zig ar
QEMU ?= qemu-system-x86_64
CPIO_CREATE ?= cpio -o -H newc
OVMF_DIR ?= /opt/homebrew/share/qemu
OVMF_CODE ?= $(OVMF_DIR)/edk2-x86_64-code.fd
OVMF_VARS ?= $(OVMF_DIR)/edk2-i386-vars.fd

UEFI_LOADER := $(ARCH_BUILD_DIR)/BOOTX64.EFI
UEFI_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/,loader.obj elf.obj enter.obj)
X86_USER_LDSCRIPT := $(ARCH_DIR)/user.ld
X86_USER_LIBDIR := $(ARCH_BUILD_DIR)/user/libc
X86_USER_CRT := $(X86_USER_LIBDIR)/crt0.o
X86_USER_SYSCALLS := $(X86_USER_LIBDIR)/syscalls.o
X86_LIBC_C_OBJS := $(addprefix $(X86_USER_LIBDIR)/,$(addsuffix .o,$(LIBC_SOURCES)))
X86_LIBC_OBJS := $(X86_USER_SYSCALLS) $(X86_LIBC_C_OBJS)
X86_LIBC := $(X86_USER_LIBDIR)/libc.a
X86_USER_INIT_OBJ := $(ARCH_BUILD_DIR)/user/init.o
X86_USER_INIT := $(ARCH_BUILD_DIR)/user/init.elf
X86_USER_INIT_PROBE_OBJ := $(ARCH_BUILD_DIR)/user-test/init_probe.o
X86_USER_INIT_PROBE := $(ARCH_BUILD_DIR)/user-test/init_probe.elf
X86_USER_C_PROBE_OBJ := $(ARCH_BUILD_DIR)/user-test/c_probe.o
X86_USER_C_PROBE := $(ARCH_BUILD_DIR)/user-test/c_probe.elf
X86_USER_COMMAND_OBJS := $(addprefix $(ARCH_BUILD_DIR)/user/,$(addsuffix .o,$(USER_COMMANDS)))
X86_SHELL_OBJS := $(addprefix $(ARCH_BUILD_DIR)/user/,sh_edit.o sh_parse.o sh_complete.o)
X86_ROOTDIR := $(ARCH_BUILD_DIR)/rootfs
X86_ROOT_DIRS := bin dev tmp proc
X86_ROOT_FILES := init $(addprefix bin/,$(USER_COMMANDS))
X86_INITRAMFS := $(ARCH_BUILD_DIR)/initramfs.cpio
X86_USER_TEST_ROOTDIR := $(ARCH_BUILD_DIR)/user-test/rootfs
X86_USER_TESTS := mmap signals time poll libc rusage
X86_USER_TEST_OBJS := $(addprefix $(ARCH_BUILD_DIR)/user-test/,$(addsuffix .o,$(X86_USER_TESTS)))
X86_USER_TEST_FILES := $(X86_ROOT_FILES) test/c-probe test/input.txt test/truncated $(addprefix test/,$(X86_USER_TESTS))
X86_USER_TEST_INITRAMFS := $(ARCH_BUILD_DIR)/user-test/initramfs.cpio
X86_KERNEL := $(ARCH_BUILD_DIR)/minux.elf
X86_COMMON_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/,mm/memblock.o mm/buddy.o mm/slab.o mm/mm.o mm/uaccess.o mm/ioremap.o \
    kernel/panic.o kernel/printk.o kernel/hwinfo.o kernel/task.o kernel/sched.o kernel/syscall.o kernel/elf.o kernel/exec.o kernel/signal.o kernel/time.o \
    fs/vfs.o fs/dcache.o fs/ramfs.o fs/initramfs.o fs/fdtable.o fs/console.o fs/poll.o fs/pipe.o fs/procfs.o fs/ext2.o block/block.o init/main.o init/rootfs.o \
    lib/string.o lib/vsprintf.o drivers/pci/pci.o drivers/net/igc.o drivers/net/igc_net.o) \
    $(patsubst %.c,$(ARCH_BUILD_DIR)/%.o,$(wildcard net/*.c drivers/tty/*.c))
X86_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/,entry.o kernel.o paging.o ioremap.o acpi.o aml.o irq.o ioapic.o serial.o \
    trap.o trap_entry.o syscall.o timer.o switch_to.o init/images.o) $(X86_COMMON_OBJECTS)
X86_SELFTEST_MAIN := $(ARCH_BUILD_DIR)/selftest/main.o
X86_SELFTEST_OBJECTS := $(filter-out $(ARCH_BUILD_DIR)/init/main.o,$(X86_OBJECTS)) $(X86_SELFTEST_MAIN)
UEFI_IMAGE := $(ARCH_BUILD_DIR)/boot-fat32.img
X86_FAULT_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/fault-test/,start.o page_fault.o)
X86_FAULT_KERNEL := $(ARCH_BUILD_DIR)/fault-test/minux.elf
X86_FAULT_IMAGE := $(ARCH_BUILD_DIR)/fault-test/boot-fat32.img
X86_MEMORY_SUITES := $(addprefix $(ARCH_BUILD_DIR)/memory-test/tests/,test_memblock.o test_buddy.o test_slab.o)
X86_MEMORY_ARCH_TESTS := $(addprefix $(ARCH_BUILD_DIR)/memory-test/,allocator.o user_paging.o power.o)
X86_MEMORY_OBJECTS := $(ARCH_BUILD_DIR)/memory-test/start.o $(X86_MEMORY_ARCH_TESTS) $(X86_MEMORY_SUITES)
X86_MEMORY_KERNEL := $(ARCH_BUILD_DIR)/memory-test/minux.elf
X86_MEMORY_IMAGE := $(ARCH_BUILD_DIR)/memory-test/boot-fat32.img
X86_TIMER_TEST_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/timer-test/,start.o selftest.o)
X86_TIMER_TEST_KERNEL := $(ARCH_BUILD_DIR)/timer-test/minux.elf
X86_TIMER_TEST_IMAGE := $(ARCH_BUILD_DIR)/timer-test/boot-fat32.img
X86_SCHED_SUITES := $(addprefix $(ARCH_BUILD_DIR)/sched-test/tests/,test_task.o test_sched.o test_time.o test_preempt.o)
X86_SCHED_TEST_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/sched-test/,start.o selftest.o) $(X86_SCHED_SUITES)
X86_SCHED_TEST_KERNEL := $(ARCH_BUILD_DIR)/sched-test/minux.elf
X86_SCHED_TEST_IMAGE := $(ARCH_BUILD_DIR)/sched-test/boot-fat32.img
X86_USER_TEST_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/user-test/,start.o images.o user_mode.o user_probe.o)
X86_USER_TEST_KERNEL := $(ARCH_BUILD_DIR)/user-test/minux.elf
X86_USER_TEST_IMAGE := $(ARCH_BUILD_DIR)/user-test/boot-fat32.img
X86_IGC_TEST_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/igc-test/,start.o selftest.o)
X86_IGC_TEST_KERNEL := $(ARCH_BUILD_DIR)/igc-test/minux.elf
X86_IGC_TEST_IMAGE := $(ARCH_BUILD_DIR)/igc-test/boot-fat32.img
UEFI_PROBE_OBJ := $(ARCH_BUILD_DIR)/probe/probe.obj
UEFI_PROBE := $(ARCH_BUILD_DIR)/probe/BOOTX64.EFI
UEFI_PROBE_IMAGE := $(ARCH_BUILD_DIR)/probe/boot-fat32.img
X86_QEMU_CONSOLE ?= -nographic
X86_QEMU_MEMORY ?= 256M
x86_qemu_boot = $(QEMU) -machine q35 -accel tcg -smp 1 -m "$(X86_QEMU_MEMORY)" -nic none \
    -drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
    -drive if=pflash,format=raw,file="$(1)" \
    -drive if=none,id=boot,format=raw,readonly=on,file="$(2)" \
    -device qemu-xhci -device usb-storage,drive=boot,bootindex=1

UEFI_TARGET := --target=x86_64-pc-windows-msvc
X86_TARGET := --target=x86_64-unknown-none-elf
X86_FREESTANDING_CFLAGS := -ffreestanding -fno-builtin -fno-stack-protector \
    -mgeneral-regs-only -Wall -Wextra -Werror -O2
X86_BOOT_CFLAGS := -std=c11 -pedantic $(X86_FREESTANDING_CFLAGS)
# The EFI loader loads the PIE without applying dynamic relocations.
X86_KERNEL_CFLAGS := -std=gnu11 $(X86_FREESTANDING_CFLAGS) -fpie -mno-red-zone -fno-asynchronous-unwind-tables \
    -fdirect-access-external-data -Iinclude -I$(ARCH_DIR)/include -I$(ARCH_BUILD_DIR)/include -MMD -MP
# First-edition x86-64 user C programs are integer-only; FP/SIMD trap into the kernel.
X86_USER_CFLAGS := -std=gnu11 $(X86_FREESTANDING_CFLAGS) -fpie -fno-asynchronous-unwind-tables \
    -fdirect-access-external-data -nostdinc -Iuser/libc/include -Iinclude/uapi -MMD -MP
X86_USER_LDFLAGS := -static --no-dynamic-linker -z max-page-size=4096 -s -T "$(X86_USER_LDSCRIPT)"

.PHONY: all test probe fault-test memory-test timer-test sched-test user-test igc-test clean
.PHONY: run run-fault-test run-memory-test run-timer-test run-sched-test run-user-test run-igc-test
.DELETE_ON_ERROR:

all: $(UEFI_IMAGE)
probe: $(UEFI_PROBE_IMAGE)
fault-test: $(X86_FAULT_IMAGE)
memory-test: $(X86_MEMORY_IMAGE)
timer-test: $(X86_TIMER_TEST_IMAGE)
sched-test: $(X86_SCHED_TEST_IMAGE)
user-test: $(X86_USER_TEST_IMAGE)
igc-test: $(X86_IGC_TEST_IMAGE)

test: $(UEFI_IMAGE) $(X86_MEMORY_IMAGE) $(X86_FAULT_IMAGE) $(X86_TIMER_TEST_IMAGE) $(X86_SCHED_TEST_IMAGE) $(X86_USER_TEST_IMAGE)
	@python3 -B tests/test_qemu_x86.py --build-dir "$(ARCH_BUILD_DIR)" --memory "$(X86_QEMU_MEMORY)" --hz $(CONFIG_HZ) \
	    --ovmf-vars "$(OVMF_VARS)" $(call x86_qemu_boot,{vars},{image}) -display none -monitor none -serial stdio

$(ARCH_BUILD_DIR)/%.obj: $(ARCH_DIR)/uefi/%.c $(ARCH_DIR)/uefi/efi.h \
                        $(ARCH_DIR)/uefi/elf.h $(ARCH_DIR)/boot.h $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(UEFI_CC) $(UEFI_TARGET) $(X86_BOOT_CFLAGS) -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/enter.obj: $(ARCH_DIR)/uefi/enter.S $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(UEFI_CC) $(UEFI_TARGET) -c "$<" -o "$@"

$(UEFI_PROBE_OBJ): $(ARCH_DIR)/uefi/probe.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(UEFI_CC) $(UEFI_TARGET) $(X86_BOOT_CFLAGS) -c "$<" -o "$@"

$(UEFI_LOADER): $(UEFI_OBJECTS)
$(UEFI_PROBE): $(UEFI_PROBE_OBJ)
$(UEFI_LOADER) $(UEFI_PROBE):
	$(UEFI_LD) /machine:x64 /subsystem:efi_application /entry:efi_main \
	    /nodefaultlib /timestamp:0 /out:"$@" $(foreach obj,$^,"$(obj)")

$(ARCH_BUILD_DIR)/%.o: $(ARCH_DIR)/%.S $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -MMD -MP -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/%.o: $(ARCH_DIR)/%.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -c "$<" -o "$@"

$(X86_COMMON_OBJECTS): $(ARCH_BUILD_DIR)/%.o: %.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -c "$<" -o "$@"

$(X86_USER_CRT): user/libc/arch/x86_64/crt0.S $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -MMD -MP -c "$<" -o "$@"

$(X86_USER_SYSCALLS): user/libc/arch/x86_64/syscalls.S $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -I$(ARCH_DIR)/include -MMD -MP -c "$<" -o "$@"

$(X86_LIBC_C_OBJS): $(X86_USER_LIBDIR)/%.o: user/libc/%.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -I$(ARCH_DIR)/include -c "$<" -o "$@"

$(X86_LIBC): $(X86_LIBC_OBJS) Makefile $(ARCH_CONFIG)
	rm -f "$@"
	$(X86_AR) rcs "$@" $(foreach obj,$(filter %.o,$^),"$(obj)")

$(X86_USER_INIT_OBJ): $(ARCH_DIR)/user/init.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -c "$<" -o "$@"

$(X86_USER_INIT): $(X86_USER_CRT) $(X86_USER_INIT_OBJ) $(X86_LIBC) $(X86_USER_LDSCRIPT)
	$(X86_LD) $(X86_USER_LDFLAGS) \
	    -o "$@" "$(X86_USER_CRT)" "$(X86_USER_INIT_OBJ)" "$(X86_LIBC)"

$(X86_USER_INIT_PROBE_OBJ): $(ARCH_DIR)/tests/user_init_probe.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -c "$<" -o "$@"

$(X86_USER_INIT_PROBE): $(X86_USER_CRT) $(X86_USER_INIT_PROBE_OBJ) $(X86_LIBC) $(X86_USER_LDSCRIPT)
	$(X86_LD) $(X86_USER_LDFLAGS) \
	    -o "$@" "$(X86_USER_CRT)" "$(X86_USER_INIT_PROBE_OBJ)" "$(X86_LIBC)"

$(X86_USER_C_PROBE_OBJ): $(ARCH_DIR)/tests/user_c_probe.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -I$(ARCH_DIR)/include -Iuser/libc -c "$<" -o "$@"

$(X86_USER_C_PROBE): $(X86_USER_CRT) $(X86_USER_C_PROBE_OBJ) $(X86_LIBC) $(X86_USER_LDSCRIPT)
	$(X86_LD) $(X86_USER_LDFLAGS) \
	    -o "$@" "$(X86_USER_CRT)" "$(X86_USER_C_PROBE_OBJ)" "$(X86_LIBC)"

$(X86_USER_COMMAND_OBJS) $(X86_SHELL_OBJS): $(ARCH_BUILD_DIR)/user/%.o: user/%.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -c "$<" -o "$@"

$(X86_ROOTDIR)/bin/sh: $(X86_SHELL_OBJS)
$(X86_ROOTDIR)/bin/%: $(X86_USER_CRT) $(ARCH_BUILD_DIR)/user/%.o $(X86_LIBC) $(X86_USER_LDSCRIPT)
	@mkdir -p "$(@D)"
	$(X86_LD) $(X86_USER_LDFLAGS) -o "$@" $(foreach obj,$(filter %.o,$^),"$(obj)") "$(X86_LIBC)"

$(X86_ROOTDIR)/init: $(X86_USER_INIT)
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_INITRAMFS): $(addprefix $(X86_ROOTDIR)/,$(X86_ROOT_FILES)) Makefile $(ARCH_CONFIG)
	@mkdir -p $(addprefix $(X86_ROOTDIR)/,$(X86_ROOT_DIRS))
	cd "$(X86_ROOTDIR)" && printf '%s\n' $(X86_ROOT_DIRS) $(X86_ROOT_FILES) | $(CPIO_CREATE) > ../initramfs.cpio.tmp
	mv "$(ARCH_BUILD_DIR)/initramfs.cpio.tmp" "$@"

$(ARCH_BUILD_DIR)/init/images.o: init/images.S $(X86_INITRAMFS) $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -DINITRAMFS='"$(X86_INITRAMFS)"' -MMD -MP -c "$<" -o "$@"

$(X86_USER_TEST_ROOTDIR)/init: $(X86_USER_INIT_PROBE)
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_USER_TEST_ROOTDIR)/test/c-probe: $(X86_USER_C_PROBE)
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_USER_TEST_ROOTDIR)/test/input.txt: $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	printf 'minux v4.5 initramfs read ok\n' > "$@.tmp"
	mv "$@.tmp" "$@"

$(X86_USER_TEST_ROOTDIR)/test/truncated: $(X86_USER_INIT_PROBE)
	@mkdir -p "$(@D)"
	head -c 4 "$<" > "$@"

$(X86_USER_TEST_ROOTDIR)/bin/%: $(X86_ROOTDIR)/bin/%
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_USER_TEST_OBJS): $(ARCH_BUILD_DIR)/user-test/%.o: tests/user/%.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -c "$<" -o "$@"

$(addprefix $(X86_USER_TEST_ROOTDIR)/test/,$(X86_USER_TESTS)): $(X86_USER_TEST_ROOTDIR)/test/%: $(X86_USER_CRT) $(ARCH_BUILD_DIR)/user-test/%.o $(X86_LIBC) $(X86_USER_LDSCRIPT)
	@mkdir -p "$(@D)"
	$(X86_LD) $(X86_USER_LDFLAGS) -o "$@" $(foreach obj,$(filter %.o,$^),"$(obj)") "$(X86_LIBC)"

$(X86_USER_TEST_INITRAMFS): $(addprefix $(X86_USER_TEST_ROOTDIR)/,$(X86_USER_TEST_FILES)) Makefile $(ARCH_CONFIG)
	@mkdir -p $(addprefix $(X86_USER_TEST_ROOTDIR)/,$(X86_ROOT_DIRS) test)
	cd "$(X86_USER_TEST_ROOTDIR)" && printf '%s\n' $(X86_ROOT_DIRS) test $(X86_USER_TEST_FILES) | $(CPIO_CREATE) > ../initramfs.cpio.tmp
	mv "$(ARCH_BUILD_DIR)/user-test/initramfs.cpio.tmp" "$@"

$(ARCH_BUILD_DIR)/user-test/images.o: init/images.S $(X86_USER_TEST_INITRAMFS) $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -DINITRAMFS='"$(X86_USER_TEST_INITRAMFS)"' -MMD -MP -c "$<" -o "$@"

$(X86_SELFTEST_MAIN): init/main.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -DCONFIG_SELFTEST -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/fault-test/start.o: X86_TEST_CONFIG := CONFIG_X86_PAGE_FAULT_TEST
$(ARCH_BUILD_DIR)/memory-test/start.o: X86_TEST_CONFIG := CONFIG_X86_MEMORY_TEST
$(ARCH_BUILD_DIR)/timer-test/start.o: X86_TEST_CONFIG := CONFIG_X86_TIMER_TEST
$(ARCH_BUILD_DIR)/sched-test/start.o: X86_TEST_CONFIG := CONFIG_X86_SCHED_TEST
$(ARCH_BUILD_DIR)/user-test/start.o: X86_TEST_CONFIG := CONFIG_X86_USER_TEST
$(ARCH_BUILD_DIR)/igc-test/start.o: X86_TEST_CONFIG := CONFIG_X86_IGC_TEST
$(ARCH_BUILD_DIR)/fault-test/start.o $(ARCH_BUILD_DIR)/memory-test/start.o \
    $(ARCH_BUILD_DIR)/timer-test/start.o $(ARCH_BUILD_DIR)/sched-test/start.o \
    $(ARCH_BUILD_DIR)/user-test/start.o $(ARCH_BUILD_DIR)/igc-test/start.o: $(ARCH_DIR)/tests/start.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -Itests -DCONFIG_SELFTEST -D$(X86_TEST_CONFIG) -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/fault-test/page_fault.o: $(ARCH_DIR)/tests/page_fault.S $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -MMD -MP -c "$<" -o "$@"

$(X86_MEMORY_ARCH_TESTS): $(ARCH_BUILD_DIR)/memory-test/%.o: $(ARCH_DIR)/tests/%.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -Itests -c "$<" -o "$@"

$(X86_MEMORY_SUITES): $(ARCH_BUILD_DIR)/memory-test/%.o: %.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -DCONFIG_SELFTEST -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/timer-test/selftest.o: $(ARCH_DIR)/tests/timer.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/sched-test/selftest.o: $(ARCH_DIR)/tests/sched.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -Itests -c "$<" -o "$@"

$(X86_SCHED_SUITES): $(ARCH_BUILD_DIR)/sched-test/%.o: %.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/user-test/user_mode.o: $(ARCH_DIR)/tests/user_mode.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/user-test/user_probe.o: $(ARCH_DIR)/tests/user_probe.S $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -Iinclude -I$(ARCH_DIR)/include -MMD -MP -c "$<" -o "$@"

$(ARCH_BUILD_DIR)/igc-test/selftest.o: $(ARCH_DIR)/tests/igc.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_KERNEL_CFLAGS) -c "$<" -o "$@"

$(X86_OBJECTS) $(X86_SELFTEST_MAIN) $(X86_FAULT_OBJECTS) $(X86_MEMORY_OBJECTS) \
    $(X86_TIMER_TEST_OBJECTS) $(X86_SCHED_TEST_OBJECTS) $(X86_USER_TEST_OBJECTS) $(X86_IGC_TEST_OBJECTS): $(KERNEL_CONFIG_HEADER)

$(X86_KERNEL): $(X86_OBJECTS)
$(X86_FAULT_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_FAULT_OBJECTS)
$(X86_MEMORY_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_MEMORY_OBJECTS)
$(X86_TIMER_TEST_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_TIMER_TEST_OBJECTS)
$(X86_SCHED_TEST_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_SCHED_TEST_OBJECTS)
$(X86_USER_TEST_KERNEL): $(filter-out $(ARCH_BUILD_DIR)/init/images.o,$(X86_SELFTEST_OBJECTS)) $(X86_USER_TEST_OBJECTS)
$(X86_IGC_TEST_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_IGC_TEST_OBJECTS)
$(X86_KERNEL) $(X86_FAULT_KERNEL) $(X86_MEMORY_KERNEL) $(X86_TIMER_TEST_KERNEL) \
    $(X86_SCHED_TEST_KERNEL) $(X86_USER_TEST_KERNEL) $(X86_IGC_TEST_KERNEL): $(ARCH_DIR)/kernel.ld
	$(X86_LD) -pie --no-dynamic-linker -z max-page-size=4096 -T "$(ARCH_DIR)/kernel.ld" \
	    -o "$@" $(foreach obj,$(filter %.o,$^),"$(obj)")

$(UEFI_IMAGE): $(UEFI_LOADER) $(X86_KERNEL) $(ARCH_CONFIG)
$(X86_FAULT_IMAGE): $(UEFI_LOADER) $(X86_FAULT_KERNEL) $(ARCH_CONFIG)
$(X86_MEMORY_IMAGE): $(UEFI_LOADER) $(X86_MEMORY_KERNEL) $(ARCH_CONFIG)
$(X86_TIMER_TEST_IMAGE): $(UEFI_LOADER) $(X86_TIMER_TEST_KERNEL) $(ARCH_CONFIG)
$(X86_SCHED_TEST_IMAGE): $(UEFI_LOADER) $(X86_SCHED_TEST_KERNEL) $(ARCH_CONFIG)
$(X86_USER_TEST_IMAGE): $(UEFI_LOADER) $(X86_USER_TEST_KERNEL) $(ARCH_CONFIG)
$(X86_IGC_TEST_IMAGE): $(UEFI_LOADER) $(X86_IGC_TEST_KERNEL) $(ARCH_CONFIG)
$(UEFI_PROBE_IMAGE): $(UEFI_PROBE) $(ARCH_CONFIG)
$(UEFI_IMAGE) $(X86_FAULT_IMAGE) $(X86_MEMORY_IMAGE) $(X86_TIMER_TEST_IMAGE) \
    $(X86_SCHED_TEST_IMAGE) $(X86_USER_TEST_IMAGE) $(X86_IGC_TEST_IMAGE) $(UEFI_PROBE_IMAGE):
	@set -e; \
	    image=$$(mktemp "$@.XXXXXX"); \
	    trap 'rm -f -- "$$image"' EXIT; \
	    mformat -i "$$image" -C -F -T 131072 -c 1 ::; \
	    mmd -i "$$image" ::/EFI ::/EFI/BOOT; \
	    mcopy -i "$$image" "$<" ::/EFI/BOOT/BOOTX64.EFI; \
	    $(foreach kernel,$(filter %.elf,$^),mcopy -i "$$image" "$(kernel)" ::/EFI/BOOT/MINUX.ELF;) \
	    mv "$$image" "$@"

run: $(UEFI_IMAGE)
run-fault-test: $(X86_FAULT_IMAGE)
run-memory-test: $(X86_MEMORY_IMAGE)
run-timer-test: $(X86_TIMER_TEST_IMAGE)
run-sched-test: $(X86_SCHED_TEST_IMAGE)
run-user-test: $(X86_USER_TEST_IMAGE)
run-igc-test: $(X86_IGC_TEST_IMAGE)
run-fault-test run-memory-test run-timer-test run-sched-test run-user-test run-igc-test: X86_REBOOT_FLAGS := -no-reboot
run-timer-test run-sched-test: X86_TIMING_FLAGS := -icount shift=3,sleep=off
run run-fault-test run-memory-test run-timer-test run-sched-test run-user-test run-igc-test:
	@set -e; \
	    vars=$$(mktemp "$(ARCH_BUILD_DIR)/ovmf-vars.XXXXXX"); \
	    trap 'rm -f -- "$$vars"' EXIT; \
	    cp "$(OVMF_VARS)" "$$vars"; \
	    $(call x86_qemu_boot,$$vars,$<) $(X86_REBOOT_FLAGS) $(X86_TIMING_FLAGS) $(X86_QEMU_CONSOLE)

clean:
	rm -f -- $(foreach file,$(KERNEL_CONFIG_HEADER) $(UEFI_OBJECTS) $(X86_OBJECTS) $(X86_OBJECTS:.o=.d) $(UEFI_LOADER) $(X86_KERNEL) \
	    $(X86_SELFTEST_MAIN) $(X86_SELFTEST_MAIN:.o=.d) \
	    $(X86_USER_CRT) $(X86_USER_CRT:.o=.d) $(X86_LIBC_OBJS) $(X86_LIBC_OBJS:.o=.d) $(X86_LIBC) \
	    $(X86_USER_INIT_OBJ) $(X86_USER_INIT_OBJ:.o=.d) $(X86_USER_INIT) \
	    $(X86_USER_INIT_PROBE_OBJ) $(X86_USER_INIT_PROBE_OBJ:.o=.d) $(X86_USER_INIT_PROBE) \
	    $(X86_USER_COMMAND_OBJS) $(X86_USER_COMMAND_OBJS:.o=.d) $(X86_SHELL_OBJS) $(X86_SHELL_OBJS:.o=.d) \
	    $(X86_USER_TEST_OBJS) $(X86_USER_TEST_OBJS:.o=.d) \
	    $(X86_USER_C_PROBE_OBJ) $(X86_USER_C_PROBE_OBJ:.o=.d) $(X86_USER_C_PROBE) \
	    $(X86_INITRAMFS) $(X86_USER_TEST_INITRAMFS) $(UEFI_IMAGE) $(UEFI_PROBE_OBJ) $(UEFI_PROBE) $(UEFI_PROBE_IMAGE) \
	    $(X86_FAULT_OBJECTS) $(X86_FAULT_OBJECTS:.o=.d) $(X86_FAULT_KERNEL) $(X86_FAULT_IMAGE) \
	    $(X86_MEMORY_OBJECTS) $(X86_MEMORY_OBJECTS:.o=.d) $(X86_MEMORY_KERNEL) $(X86_MEMORY_IMAGE) \
	    $(X86_TIMER_TEST_OBJECTS) $(X86_TIMER_TEST_OBJECTS:.o=.d) $(X86_TIMER_TEST_KERNEL) $(X86_TIMER_TEST_IMAGE) \
	    $(X86_SCHED_TEST_OBJECTS) $(X86_SCHED_TEST_OBJECTS:.o=.d) $(X86_SCHED_TEST_KERNEL) $(X86_SCHED_TEST_IMAGE) \
	    $(X86_IGC_TEST_OBJECTS) $(X86_IGC_TEST_OBJECTS:.o=.d) $(X86_IGC_TEST_KERNEL) $(X86_IGC_TEST_IMAGE) \
	    $(X86_USER_TEST_OBJECTS) $(X86_USER_TEST_OBJECTS:.o=.d) $(X86_USER_TEST_KERNEL) $(X86_USER_TEST_IMAGE),"$(file)")
	rm -rf -- "$(X86_ROOTDIR)" "$(X86_USER_TEST_ROOTDIR)"

-include $(X86_OBJECTS:.o=.d) $(X86_USER_CRT:.o=.d) $(X86_LIBC_OBJS:.o=.d) \
    $(X86_SELFTEST_MAIN:.o=.d) \
    $(X86_USER_INIT_OBJ:.o=.d) $(X86_USER_C_PROBE_OBJ:.o=.d) \
    $(X86_USER_INIT_PROBE_OBJ:.o=.d) $(X86_USER_COMMAND_OBJS:.o=.d) $(X86_SHELL_OBJS:.o=.d) \
    $(X86_USER_TEST_OBJS:.o=.d) \
    $(X86_FAULT_OBJECTS:.o=.d) $(X86_MEMORY_OBJECTS:.o=.d) \
    $(X86_TIMER_TEST_OBJECTS:.o=.d) $(X86_SCHED_TEST_OBJECTS:.o=.d) $(X86_USER_TEST_OBJECTS:.o=.d) \
    $(X86_IGC_TEST_OBJECTS:.o=.d)
