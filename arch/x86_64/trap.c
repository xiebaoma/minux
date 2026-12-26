#include <minux/bug.h>
#include <minux/mm.h>
#include <minux/signal.h>
#include <minux/stddef.h>
#include <minux/switch_to.h>
#include <minux/task.h>
#include "paging.h"
#include "serial.h"
#include "timer.h"
#include "trap.h"

#define IDT_INTERRUPT_GATE 0x8e /* Present, DPL 0, 64-bit interrupt gate. */
#define GDT_AVAILABLE_TSS (UINT64_C(0x89) << 40)
#define CR0_TS (UINT64_C(1) << 3)
#define RFLAGS_RESERVED_BIT (UINT64_C(1) << 1)
#define CS_RPL_MASK 3U

#define PF_PRESENT (1U << 0)
#define PF_WRITE (1U << 1)
#define PF_USER (1U << 2)
#define PF_RESERVED (1U << 3)
#define PF_INSTRUCTION (1U << 4)

enum {
    X86_VECTOR_DIVIDE = 0,
    X86_VECTOR_DEBUG = 1,
    X86_VECTOR_NMI = 2,
    X86_VECTOR_BREAKPOINT = 3,
    X86_VECTOR_INVALID_OP = 6,
    X86_VECTOR_DEVICE_NA = 7,
    X86_VECTOR_DOUBLE_FAULT = 8,
    X86_VECTOR_X87 = 16,
    X86_VECTOR_ALIGNMENT = 17,
    X86_VECTOR_MACHINE_CHECK = 18,
    X86_VECTOR_SIMD = 19,
};

struct x86_descriptor_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct x86_idt_gate {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
};

struct x86_tss {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3, io_bitmap_offset;
} __attribute__((packed));

_Static_assert(sizeof(struct x86_descriptor_pointer) == 10, "x86 GDTR/IDTR size");
_Static_assert(sizeof(struct x86_idt_gate) == 16, "x86-64 IDT gate size");
_Static_assert(sizeof(struct x86_tss) == 104, "x86-64 TSS size");
_Static_assert(offsetof(struct x86_tss, rsp0) == X86_TSS_RSP0_OFFSET, "x86-64 TSS RSP0 offset");
_Static_assert(offsetof(struct x86_tss, io_bitmap_offset) == 102, "x86-64 TSS I/O map offset");
_Static_assert(sizeof(struct pt_regs) == X86_PT_REGS_SIZE, "x86 trap frame size");
_Static_assert(offsetof(struct pt_regs, vector) == 15 * 8, "x86 vector offset");
_Static_assert(offsetof(struct pt_regs, rip) == offsetof(struct pt_regs, vector) + X86_TRAP_METADATA_SIZE,
               "x86 hardware frame offset");

/* LTR sets the busy bit in the writable TSS descriptor. */
_Alignas(16) static uint64_t gdt[X86_TSS_SELECTOR / 8 + 2] = {
    [0] = 0,
    [X86_KERNEL_CS / 8] = UINT64_C(0x00af9b000000ffff),
    [X86_KERNEL_DS / 8] = UINT64_C(0x00cf93000000ffff),
    [X86_USER_DS / 8] = UINT64_C(0x00cff3000000ffff),
    [X86_USER_CS / 8] = UINT64_C(0x00affb000000ffff),
};
_Alignas(16) static struct x86_idt_gate idt[X86_IDT_COUNT];
_Alignas(16) struct x86_tss x86_tss __attribute__((visibility("hidden")));

extern const int32_t x86_exception_offsets[X86_EXCEPTION_COUNT];
void x86_load_gdt(const struct x86_descriptor_pointer *gdtr);
void x86_timer_irq_entry(void) __attribute__((visibility("hidden")));
void x86_com1_irq_entry(void) __attribute__((visibility("hidden")));
void x86_spurious_irq_entry(void) __attribute__((visibility("hidden")));

static void set_interrupt_gate(unsigned int vector, uintptr_t handler)
{
    idt[vector] = (struct x86_idt_gate){
        .offset_low = (uint16_t)handler,
        .selector = X86_KERNEL_CS,
        .attributes = IDT_INTERRUPT_GATE,
        .offset_middle = (uint16_t)(handler >> 16),
        .offset_high = (uint32_t)(handler >> 32),
    };
}

void x86_trap_init(void)
{
    struct x86_descriptor_pointer gdtr, idtr;
    uintptr_t tss_base = (uintptr_t)&x86_tss;
    uint64_t cr0;

    /* Store the bases at run time, after the loader has chosen the load address. */
    x86_tss.io_bitmap_offset = sizeof(x86_tss);
    gdt[X86_TSS_SELECTOR / 8] = (sizeof(x86_tss) - 1) | GDT_AVAILABLE_TSS |
                               ((tss_base & UINT64_C(0x00ffffff)) << 16) |
                               ((tss_base & UINT64_C(0xff000000)) << 32);
    gdt[X86_TSS_SELECTOR / 8 + 1] = tss_base >> 32;
    gdtr.limit = sizeof(gdt) - 1;
    gdtr.base = (uintptr_t)gdt;
    idtr.limit = sizeof(idt) - 1;
    idtr.base = (uintptr_t)idt;

    for (unsigned int vector = 0; vector < X86_EXCEPTION_COUNT; vector++) {
        /* The signed offsets keep the exception table free of ELF relocations. */
        uintptr_t handler = (uintptr_t)x86_exception_offsets + x86_exception_offsets[vector];

        set_interrupt_gate(vector, handler);
    }
    set_interrupt_gate(X86_VECTOR_LAPIC_TIMER, (uintptr_t)x86_timer_irq_entry);
    set_interrupt_gate(X86_VECTOR_COM1, (uintptr_t)x86_com1_irq_entry);
    set_interrupt_gate(X86_VECTOR_LAPIC_SPURIOUS, (uintptr_t)x86_spurious_irq_entry);

    x86_load_gdt(&gdtr);
    __asm__ volatile("lidt %0" : : "m"(idtr) : "memory");
    __asm__ volatile("ltr %0" : : "r"((uint16_t)X86_TSS_SELECTOR) : "memory");

    /* Integer-only contexts turn floating-point and SIMD use into a user fault. */
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0 | CR0_TS) : "memory");
}

void arch_setup_user_regs(struct pt_regs *regs, uintptr_t user_pc, uintptr_t user_sp)
{
    *regs = (struct pt_regs){
        .rip = user_pc,
        .cs = X86_USER_CS,
        .rflags = RFLAGS_RESERVED_BIT | X86_RFLAGS_IF,
        .rsp = user_sp,
        .ss = X86_USER_DS,
    };
}

struct arch_thread_context *arch_init_user_thread(void *stack_top, void (*start)(void),
                                                 uintptr_t user_pc, uintptr_t user_sp)
{
    struct pt_regs *regs = (struct pt_regs *)((char *)stack_top - sizeof(*regs));

    arch_setup_user_regs(regs, user_pc, user_sp);
    return arch_init_thread(regs, start);
}

struct arch_thread_context *arch_init_fork_thread(void *stack_top, void (*start)(void),
                                                 const struct pt_regs *parent)
{
    struct pt_regs *regs = (struct pt_regs *)((char *)stack_top - sizeof(*regs));

    *regs = *parent;
    regs->rax = 0;
    return arch_init_thread(regs, start);
}

void x86_validate_user_return(const struct pt_regs *regs)
{
    /* IRET also requires a canonical RSP, even if the user never accesses it. */
    bool canonical_rsp = regs->rsp < X86_USER_LIMIT ||
                         regs->rsp >= X86_DIRECT_MAP_BASE;

    if (regs->rip < X86_USER_BASE || regs->rip >= X86_USER_LIMIT || !canonical_rsp) {
        pr_warn("user task %d: invalid return RIP=0x%llx RSP=0x%llx\n",
                task_current()->pid, (u64)regs->rip, (u64)regs->rsp);
        task_exit_current(SIGSEGV);
    }
}

static unsigned int fault_access(uint64_t error)
{
    if (error & PF_INSTRUCTION)
        return VM_EXEC;
    if (error & PF_WRITE)
        return VM_WRITE;
    return VM_READ;
}

static int exception_signal(uint64_t vector)
{
    switch (vector) {
    case X86_VECTOR_DIVIDE:
    case X86_VECTOR_X87:
    case X86_VECTOR_SIMD:
        return SIGFPE;
    case X86_VECTOR_DEBUG:
    case X86_VECTOR_BREAKPOINT:
        return SIGTRAP;
    case X86_VECTOR_INVALID_OP:
    case X86_VECTOR_DEVICE_NA:
        return SIGILL;
    case X86_VECTOR_ALIGNMENT:
        return SIGBUS;
    default:
        return SIGSEGV;
    }
}

void x86_trap_handler(const struct pt_regs *regs)
{
    uint64_t vector = regs->vector, cr2 = 0;

    if (vector == X86_VECTOR_LAPIC_TIMER) {
        x86_timer_interrupt((regs->cs & CS_RPL_MASK) == CS_RPL_MASK);
        goto out;
    }
    if (vector == X86_VECTOR_COM1) {
        x86_com1_interrupt();
        goto out;
    }
    if (vector == X86_VECTOR_PAGE_FAULT)
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    if ((regs->cs & CS_RPL_MASK) != CS_RPL_MASK || vector == X86_VECTOR_NMI ||
        vector == X86_VECTOR_DOUBLE_FAULT || vector == X86_VECTOR_MACHINE_CHECK)
        x86_kernel_exception(regs, cr2);

    struct task_struct *task = task_current();

    BUG_ON(!task || !task->mm);
    if (vector == X86_VECTOR_PAGE_FAULT) {
        /* A present write fault may also be a COW page. */
        if ((regs->error_code & (PF_USER | PF_RESERVED)) == PF_USER &&
            (!(regs->error_code & PF_PRESENT) || (regs->error_code & PF_WRITE)) &&
            mm_handle_user_fault(task->mm, cr2, fault_access(regs->error_code)))
            goto out;
        pr_warn("user task %d: x86 page fault error=0x%llx RIP=0x%llx CR2=0x%llx\n",
                task->pid, (u64)regs->error_code, (u64)regs->rip, (u64)cr2);
    } else {
        pr_warn("user task %d: x86 exception vector=%llu error=0x%llx RIP=0x%llx\n",
                task->pid, (u64)vector, (u64)regs->error_code, (u64)regs->rip);
    }
    task_exit_current(exception_signal(vector));

out:
    if ((regs->cs & CS_RPL_MASK) == CS_RPL_MASK) {
        x86_validate_user_return(regs);
        signal_deliver_pending();
    }
}
