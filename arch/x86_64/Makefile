ARCH_BUILD_DIR := build-x86_64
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
X86_LIBC_C_OBJS := $(addprefix $(X86_USER_LIBDIR)/,errno.o sys.o ctype.o string.o malloc.o env.o write_all.o)
X86_LIBC_OBJS := $(X86_USER_SYSCALLS) $(X86_LIBC_C_OBJS)
X86_LIBC := $(X86_USER_LIBDIR)/libc.a
X86_USER_INIT_OBJ := $(ARCH_BUILD_DIR)/user/init.o
X86_USER_INIT := $(ARCH_BUILD_DIR)/user/init.elf
X86_USER_C_PROBE_OBJ := $(ARCH_BUILD_DIR)/user-test/c_probe.o
X86_USER_C_PROBE := $(ARCH_BUILD_DIR)/user-test/c_probe.elf
X86_ROOTDIR := $(ARCH_BUILD_DIR)/rootfs
X86_INITRAMFS := $(ARCH_BUILD_DIR)/initramfs.cpio
X86_USER_TEST_ROOTDIR := $(ARCH_BUILD_DIR)/user-test/rootfs
X86_USER_TEST_INITRAMFS := $(ARCH_BUILD_DIR)/user-test/initramfs.cpio
X86_KERNEL := $(ARCH_BUILD_DIR)/minux.elf
X86_COMMON_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/,mm/memblock.o mm/buddy.o mm/slab.o mm/mm.o mm/uaccess.o \
    kernel/panic.o kernel/printk.o kernel/hwinfo.o kernel/task.o kernel/sched.o kernel/syscall.o kernel/elf.o kernel/exec.o \
    fs/vfs.o fs/ramfs.o fs/initramfs.o fs/fdtable.o fs/console.o fs/poll.o init/main.o init/rootfs.o \
    lib/string.o lib/vsprintf.o) $(patsubst %.c,$(ARCH_BUILD_DIR)/%.o,$(wildcard net/*.c))
X86_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/,entry.o kernel.o paging.o acpi.o irq.o \
    trap.o trap_entry.o syscall.o timer.o switch_to.o init/images.o) $(X86_COMMON_OBJECTS)
X86_SELFTEST_MAIN := $(ARCH_BUILD_DIR)/selftest/main.o
X86_SELFTEST_OBJECTS := $(filter-out $(ARCH_BUILD_DIR)/init/main.o,$(X86_OBJECTS)) $(X86_SELFTEST_MAIN)
UEFI_IMAGE := $(ARCH_BUILD_DIR)/boot-fat32.img
X86_FAULT_OBJECTS := $(addprefix $(ARCH_BUILD_DIR)/fault-test/,start.o page_fault.o)
X86_FAULT_KERNEL := $(ARCH_BUILD_DIR)/fault-test/minux.elf
X86_FAULT_IMAGE := $(ARCH_BUILD_DIR)/fault-test/boot-fat32.img
X86_MEMORY_SUITES := $(addprefix $(ARCH_BUILD_DIR)/memory-test/tests/,test_memblock.o test_buddy.o test_slab.o)
X86_MEMORY_ARCH_TESTS := $(addprefix $(ARCH_BUILD_DIR)/memory-test/,allocator.o user_paging.o)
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
UEFI_PROBE_OBJ := $(ARCH_BUILD_DIR)/probe/probe.obj
UEFI_PROBE := $(ARCH_BUILD_DIR)/probe/BOOTX64.EFI
UEFI_PROBE_IMAGE := $(ARCH_BUILD_DIR)/probe/boot-fat32.img
X86_QEMU_CONSOLE ?= -nographic
X86_QEMU_MEMORY ?= 256M

UEFI_TARGET := --target=x86_64-pc-windows-msvc
X86_TARGET := --target=x86_64-unknown-none-elf
X86_FREESTANDING_CFLAGS := -ffreestanding -fno-builtin -fno-stack-protector \
    -mgeneral-regs-only -Wall -Wextra -Werror -O2
X86_BOOT_CFLAGS := -std=c11 -pedantic $(X86_FREESTANDING_CFLAGS)
# The EFI loader loads the PIE without applying dynamic relocations.
X86_KERNEL_CFLAGS := -std=gnu11 $(X86_FREESTANDING_CFLAGS) -fpie -mno-red-zone -fno-asynchronous-unwind-tables \
    -fdirect-access-external-data -Iinclude -I$(ARCH_DIR)/include -MMD -MP
# First-edition x86-64 user C programs are integer-only; FP/SIMD trap into the kernel.
X86_USER_CFLAGS := -std=gnu11 $(X86_FREESTANDING_CFLAGS) -fpie -fno-asynchronous-unwind-tables \
    -fdirect-access-external-data -nostdinc -Iuser/libc/include -Iinclude/uapi -MMD -MP

.PHONY: all probe fault-test memory-test timer-test sched-test user-test clean
.PHONY: run run-fault-test run-memory-test run-timer-test run-sched-test run-user-test
.DELETE_ON_ERROR:

all: $(UEFI_IMAGE)
probe: $(UEFI_PROBE_IMAGE)
fault-test: $(X86_FAULT_IMAGE)
memory-test: $(X86_MEMORY_IMAGE)
timer-test: $(X86_TIMER_TEST_IMAGE)
sched-test: $(X86_SCHED_TEST_IMAGE)
user-test: $(X86_USER_TEST_IMAGE)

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

$(X86_LIBC): $(X86_LIBC_OBJS)
	rm -f "$@"
	$(X86_AR) rcs "$@" $(foreach obj,$^,"$(obj)")

$(X86_USER_INIT_OBJ): $(ARCH_DIR)/user/init.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -c "$<" -o "$@"

$(X86_USER_INIT): $(X86_USER_CRT) $(X86_USER_INIT_OBJ) $(X86_LIBC) $(X86_USER_LDSCRIPT)
	$(X86_LD) -static --no-dynamic-linker -z max-page-size=4096 -s -T "$(X86_USER_LDSCRIPT)" \
	    -o "$@" "$(X86_USER_CRT)" "$(X86_USER_INIT_OBJ)" "$(X86_LIBC)"

$(X86_USER_C_PROBE_OBJ): $(ARCH_DIR)/tests/user_c_probe.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) $(X86_USER_CFLAGS) -c "$<" -o "$@"

$(X86_USER_C_PROBE): $(X86_USER_CRT) $(X86_USER_C_PROBE_OBJ) $(X86_LIBC) $(X86_USER_LDSCRIPT)
	$(X86_LD) -static --no-dynamic-linker -z max-page-size=4096 -s -T "$(X86_USER_LDSCRIPT)" \
	    -o "$@" "$(X86_USER_CRT)" "$(X86_USER_C_PROBE_OBJ)" "$(X86_LIBC)"

$(X86_ROOTDIR)/init: $(X86_USER_INIT)
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_INITRAMFS): $(X86_ROOTDIR)/init $(ARCH_CONFIG)
	@mkdir -p "$(X86_ROOTDIR)/dev"
	cd "$(X86_ROOTDIR)" && printf '%s\n' dev init | $(CPIO_CREATE) > ../initramfs.cpio.tmp
	mv "$(ARCH_BUILD_DIR)/initramfs.cpio.tmp" "$@"

$(ARCH_BUILD_DIR)/init/images.o: init/images.S $(X86_INITRAMFS) $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(X86_CC) $(X86_TARGET) -DINITRAMFS='"$(X86_INITRAMFS)"' -MMD -MP -c "$<" -o "$@"

$(X86_USER_TEST_ROOTDIR)/init: $(X86_USER_INIT)
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_USER_TEST_ROOTDIR)/test/c-probe: $(X86_USER_C_PROBE)
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(X86_USER_TEST_ROOTDIR)/test/input.txt: $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	printf 'minux v4.5 initramfs read ok\n' > "$@.tmp"
	mv "$@.tmp" "$@"

$(X86_USER_TEST_INITRAMFS): $(X86_USER_TEST_ROOTDIR)/init $(X86_USER_TEST_ROOTDIR)/test/c-probe \
                            $(X86_USER_TEST_ROOTDIR)/test/input.txt $(ARCH_CONFIG)
	@mkdir -p "$(X86_USER_TEST_ROOTDIR)/dev" "$(X86_USER_TEST_ROOTDIR)/test"
	cd "$(X86_USER_TEST_ROOTDIR)" && printf '%s\n' dev test init test/c-probe test/input.txt | $(CPIO_CREATE) > ../initramfs.cpio.tmp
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
$(ARCH_BUILD_DIR)/fault-test/start.o $(ARCH_BUILD_DIR)/memory-test/start.o \
    $(ARCH_BUILD_DIR)/timer-test/start.o $(ARCH_BUILD_DIR)/sched-test/start.o \
    $(ARCH_BUILD_DIR)/user-test/start.o: $(ARCH_DIR)/tests/start.c $(ARCH_CONFIG)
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

$(X86_KERNEL): $(X86_OBJECTS)
$(X86_FAULT_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_FAULT_OBJECTS)
$(X86_MEMORY_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_MEMORY_OBJECTS)
$(X86_TIMER_TEST_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_TIMER_TEST_OBJECTS)
$(X86_SCHED_TEST_KERNEL): $(X86_SELFTEST_OBJECTS) $(X86_SCHED_TEST_OBJECTS)
$(X86_USER_TEST_KERNEL): $(filter-out $(ARCH_BUILD_DIR)/init/images.o,$(X86_SELFTEST_OBJECTS)) $(X86_USER_TEST_OBJECTS)
$(X86_KERNEL) $(X86_FAULT_KERNEL) $(X86_MEMORY_KERNEL) $(X86_TIMER_TEST_KERNEL) \
    $(X86_SCHED_TEST_KERNEL) $(X86_USER_TEST_KERNEL): $(ARCH_DIR)/kernel.ld
	$(X86_LD) -pie --no-dynamic-linker -z max-page-size=4096 -T "$(ARCH_DIR)/kernel.ld" \
	    -o "$@" $(foreach obj,$(filter %.o,$^),"$(obj)")

$(UEFI_IMAGE): $(UEFI_LOADER) $(X86_KERNEL) $(ARCH_CONFIG)
$(X86_FAULT_IMAGE): $(UEFI_LOADER) $(X86_FAULT_KERNEL) $(ARCH_CONFIG)
$(X86_MEMORY_IMAGE): $(UEFI_LOADER) $(X86_MEMORY_KERNEL) $(ARCH_CONFIG)
$(X86_TIMER_TEST_IMAGE): $(UEFI_LOADER) $(X86_TIMER_TEST_KERNEL) $(ARCH_CONFIG)
$(X86_SCHED_TEST_IMAGE): $(UEFI_LOADER) $(X86_SCHED_TEST_KERNEL) $(ARCH_CONFIG)
$(X86_USER_TEST_IMAGE): $(UEFI_LOADER) $(X86_USER_TEST_KERNEL) $(ARCH_CONFIG)
$(UEFI_PROBE_IMAGE): $(UEFI_PROBE) $(ARCH_CONFIG)
$(UEFI_IMAGE) $(X86_FAULT_IMAGE) $(X86_MEMORY_IMAGE) $(X86_TIMER_TEST_IMAGE) \
    $(X86_SCHED_TEST_IMAGE) $(X86_USER_TEST_IMAGE) $(UEFI_PROBE_IMAGE):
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
run run-fault-test run-memory-test run-timer-test run-sched-test run-user-test:
	@set -e; \
	    vars=$$(mktemp "$(ARCH_BUILD_DIR)/ovmf-vars.XXXXXX"); \
	    trap 'rm -f -- "$$vars"' EXIT; \
	    cp "$(OVMF_VARS)" "$$vars"; \
	    $(QEMU) -machine q35 -accel tcg -m "$(X86_QEMU_MEMORY)" $(X86_QEMU_CONSOLE) -nic none \
	        -drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
	        -drive if=pflash,format=raw,file="$$vars" \
	        -drive if=none,id=boot,format=raw,readonly=on,file="$<" \
	        -device qemu-xhci -device usb-storage,drive=boot,bootindex=1

clean:
	rm -f -- $(foreach file,$(UEFI_OBJECTS) $(X86_OBJECTS) $(X86_OBJECTS:.o=.d) $(UEFI_LOADER) $(X86_KERNEL) \
	    $(X86_SELFTEST_MAIN) $(X86_SELFTEST_MAIN:.o=.d) \
	    $(X86_USER_CRT) $(X86_USER_CRT:.o=.d) $(X86_LIBC_OBJS) $(X86_LIBC_OBJS:.o=.d) $(X86_LIBC) \
	    $(X86_USER_INIT_OBJ) $(X86_USER_INIT_OBJ:.o=.d) $(X86_USER_INIT) \
	    $(X86_USER_C_PROBE_OBJ) $(X86_USER_C_PROBE_OBJ:.o=.d) $(X86_USER_C_PROBE) \
	    $(X86_INITRAMFS) $(X86_USER_TEST_INITRAMFS) $(UEFI_IMAGE) $(UEFI_PROBE_OBJ) $(UEFI_PROBE) $(UEFI_PROBE_IMAGE) \
	    $(X86_FAULT_OBJECTS) $(X86_FAULT_OBJECTS:.o=.d) $(X86_FAULT_KERNEL) $(X86_FAULT_IMAGE) \
	    $(X86_MEMORY_OBJECTS) $(X86_MEMORY_OBJECTS:.o=.d) $(X86_MEMORY_KERNEL) $(X86_MEMORY_IMAGE) \
	    $(X86_TIMER_TEST_OBJECTS) $(X86_TIMER_TEST_OBJECTS:.o=.d) $(X86_TIMER_TEST_KERNEL) $(X86_TIMER_TEST_IMAGE) \
	    $(X86_SCHED_TEST_OBJECTS) $(X86_SCHED_TEST_OBJECTS:.o=.d) $(X86_SCHED_TEST_KERNEL) $(X86_SCHED_TEST_IMAGE) \
	    $(X86_USER_TEST_OBJECTS) $(X86_USER_TEST_OBJECTS:.o=.d) $(X86_USER_TEST_KERNEL) $(X86_USER_TEST_IMAGE),"$(file)")
	rm -rf -- "$(X86_ROOTDIR)" "$(X86_USER_TEST_ROOTDIR)"

-include $(X86_OBJECTS:.o=.d) $(X86_USER_CRT:.o=.d) $(X86_LIBC_OBJS:.o=.d) \
    $(X86_SELFTEST_MAIN:.o=.d) \
    $(X86_USER_INIT_OBJ:.o=.d) $(X86_USER_C_PROBE_OBJ:.o=.d) \
    $(X86_FAULT_OBJECTS:.o=.d) $(X86_MEMORY_OBJECTS:.o=.d) \
    $(X86_TIMER_TEST_OBJECTS:.o=.d) $(X86_SCHED_TEST_OBJECTS:.o=.d) $(X86_USER_TEST_OBJECTS:.o=.d)
