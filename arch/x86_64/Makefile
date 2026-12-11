ARCH_BUILD_DIR := build-x86_64
UEFI_CC ?= clang
UEFI_LD ?= zig lld-link
QEMU ?= qemu-system-x86_64
OVMF_DIR ?= /opt/homebrew/share/qemu
OVMF_CODE ?= $(OVMF_DIR)/edk2-x86_64-code.fd
OVMF_VARS ?= $(OVMF_DIR)/edk2-i386-vars.fd

UEFI_PROBE_OBJ := $(ARCH_BUILD_DIR)/probe.obj
UEFI_PROBE := $(ARCH_BUILD_DIR)/BOOTX64.EFI
UEFI_IMAGE := $(ARCH_BUILD_DIR)/boot-fat32.img

.PHONY: all run clean
.DELETE_ON_ERROR:

all: $(UEFI_IMAGE)

$(UEFI_PROBE_OBJ): $(ARCH_DIR)/uefi/probe.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(UEFI_CC) --target=x86_64-pc-windows-msvc -std=c11 -ffreestanding \
	    -fno-stack-protector -Wall -Wextra -Werror -pedantic -O2 -c "$<" -o "$@"

$(UEFI_PROBE): $(UEFI_PROBE_OBJ)
	$(UEFI_LD) /machine:x64 /subsystem:efi_application /entry:efi_main \
	    /nodefaultlib /timestamp:0 /out:"$@" "$<"

$(UEFI_IMAGE): $(UEFI_PROBE) $(ARCH_CONFIG)
	@set -e; \
	    image=$$(mktemp "$@.XXXXXX"); \
	    trap 'rm -f -- "$$image"' EXIT; \
	    mformat -i "$$image" -C -F -T 131072 -c 1 ::; \
	    mmd -i "$$image" ::/EFI ::/EFI/BOOT; \
	    mcopy -i "$$image" "$<" ::/EFI/BOOT/BOOTX64.EFI; \
	    mv "$$image" "$@"

run: $(UEFI_IMAGE)
	@set -e; \
	    vars=$$(mktemp "$(ARCH_BUILD_DIR)/ovmf-vars.XXXXXX"); \
	    trap 'rm -f -- "$$vars"' EXIT; \
	    cp "$(OVMF_VARS)" "$$vars"; \
	    $(QEMU) -machine q35 -accel tcg -m 256M -nographic -nic none \
	        -drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
	        -drive if=pflash,format=raw,file="$$vars" \
	        -drive if=none,id=boot,format=raw,readonly=on,file="$<" \
	        -device qemu-xhci -device usb-storage,drive=boot,bootindex=1

clean:
	rm -f -- "$(UEFI_PROBE_OBJ)" "$(UEFI_PROBE)" "$(UEFI_IMAGE)"
