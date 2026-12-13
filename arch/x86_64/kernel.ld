ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = 0;
    .text : { *(.text.entry) *(.text .text.*) } :text
    .rodata : { *(.rodata .rodata.*) } :text
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    .bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) } :data
    .rela.dyn : { *(.rela.dyn) } :data
    ASSERT(SIZEOF(.rela.dyn) == 0, "Minux early kernel requires a relocation-free PIE")

    /DISCARD/ : { *(.dynamic .dynsym .dynstr .gnu.hash .hash .eh_frame .eh_frame_hdr) }
}
