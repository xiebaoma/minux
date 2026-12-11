ARCH_BUILD_DIR := build-x86_64
UEFI_CC ?= clang
UEFI_LD ?= zig lld-link

UEFI_PROBE_OBJ := $(ARCH_BUILD_DIR)/probe.obj
UEFI_PROBE := $(ARCH_BUILD_DIR)/BOOTX64.EFI

.PHONY: all clean
.DELETE_ON_ERROR:

all: $(UEFI_PROBE)

$(UEFI_PROBE_OBJ): $(ARCH_DIR)/uefi/probe.c $(ARCH_CONFIG)
	@mkdir -p "$(@D)"
	$(UEFI_CC) --target=x86_64-pc-windows-msvc -std=c11 -ffreestanding \
	    -fno-stack-protector -Wall -Wextra -Werror -pedantic -O2 -c "$<" -o "$@"

$(UEFI_PROBE): $(UEFI_PROBE_OBJ)
	$(UEFI_LD) /machine:x64 /subsystem:efi_application /entry:efi_main \
	    /nodefaultlib /timestamp:0 /out:"$@" "$<"

clean:
	rm -f -- "$(UEFI_PROBE_OBJ)" "$(UEFI_PROBE)"
