# 单核 RV64，QEMU virt，OpenSBI。沿用 v1.0 的产物路径。
ARCH_BUILD_DIR := build
CROSS_COMPILE ?= riscv64-elf-

ARCH_CFLAGS := -mabi=lp64 -mcmodel=medany
ARCH_KERNEL_CFLAGS := -march=rv64imac_zicsr_zifencei
ARCH_USER_CFLAGS := -march=rv64imac
ARCH_LDFLAGS := --no-relax
KERNEL_LDSCRIPT := $(ARCH_DIR)/kernel.ld
USER_LDSCRIPT := $(ARCH_DIR)/user.ld
ARCH_DRIVER_DIRS := drivers/virtio

ARCH_CRT_SRC := user/libc/arch/riscv/crt0.S
ARCH_SYSCALLS_SRC := user/libc/arch/riscv/syscalls.S
ARCH_INIT_SRC := user/init.S
ARCH_TEST_INIT_SRC := tests/user/init.S
ARCH_CHILD_SRC := tests/user/child.S

# Sv39 自测与探针只链接到 RISC-V 自测内核。
ARCH_TEST_SRCS := $(wildcard $(ARCH_DIR)/tests/*.c $(ARCH_DIR)/tests/*.S)
ARCH_PIPE_TEST_SRC := tests/user/pipe.c
SERIAL_TEST := tests/test_uart_irq.py

QEMU := qemu-system-riscv64
QEMU_BASE_FLAGS := -machine virt -nographic -bios default -m 128M -smp 1
qemu_net = -netdev user,id=minux-net$(if $(1),$(COMMA)hostfwd=udp:127.0.0.1:$(1)-10.0.2.15:$(1)) \
           -device virtio-net-device,netdev=minux-net
qemu_pcap = -object filter-dump,id=minux-pcap,netdev=minux-net,file="$(1)"
QEMU_TEST_FLAGS = -icount shift=3,sleep=on \
                  -drive if=none,id=vd1,format=raw,readonly=on,file="$(TEST_BUILD)/block-test.img" \
                  -device virtio-blk-device,drive=vd1 \
                  -drive if=none,id=vd2,format=raw,file="blkdebug:$(TEST_BUILD)/blkdebug.conf:$(TEST_BUILD)/block-err.img" \
                  -device virtio-blk-device,drive=vd2 \
                  -monitor none -serial stdio
QEMU_DEBUG_FLAGS := -s -S
# 参数依次为内核 ELF 和可选的启动盘。
qemu_disk = -drive if=none,id=vd0,format=raw,file="$(1)" -device virtio-blk-device,drive=vd0
qemu_boot = $(QEMU_BASE_FLAGS) -global virtio-mmio.force-legacy=false \
            $(if $(2),$(call qemu_disk,$(2))) -kernel $(1)
