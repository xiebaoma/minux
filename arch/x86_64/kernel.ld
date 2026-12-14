ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = 0;
    _kernel_start = .;
    .text : { *(.text.entry) *(.text .text.*) } :text
    . = ALIGN(4096);
    _kernel_rodata = .;
    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4096);
    _kernel_data = .;
    .data : { *(.data .data.*) } :data
    .bss (NOLOAD) : {
        *(.bss .bss.*) *(COMMON)
        . = ALIGN(4096);
    } :data
    _kernel_end = .;
    .rela.dyn : { *(.rela.dyn) } :data
    ASSERT(SIZEOF(.rela.dyn) == 0, "Minux early kernel requires a relocation-free PIE")

    /DISCARD/ : { *(.dynamic .dynsym .dynstr .gnu.hash .hash .eh_frame .eh_frame_hdr) }
}
