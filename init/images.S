    .section .rodata
    .balign 4
    .global initramfs_start, initramfs_end
initramfs_start:
    .incbin INITRAMFS
initramfs_end:

#ifdef TESTFS
    .balign 4
    .global testfs_start, testfs_end
testfs_start:
    .incbin TESTFS
testfs_end:
#endif
