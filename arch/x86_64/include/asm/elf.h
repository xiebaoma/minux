#ifndef _ASM_X86_64_ELF_H
#define _ASM_X86_64_ELF_H

#include <minux/paging.h>
#include <minux/types.h>

#define EM_X86_64 62

static inline bool arch_elf_supported(u16 machine, u32 flags, u64 entry)
{
    return machine == EM_X86_64 && !flags &&
           entry >= arch_user_base() && entry < arch_user_limit();
}

#define ARCH_STACK_ALIGN 16

#endif
