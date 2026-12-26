#include <asm/unistd.h>
#include <minux/dirent.h>
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fdtable.h>
#include <minux/mman.h>
#include <minux/signal.h>
#include <minux/syscall.h>
#include "user_wait_probe.h"

    .macro probe_action action
    li      a0, \action
    li      a7, __NR_test_wait
    ecall
    .endm

    .macro wait4 pid, status, opts=0
    mv      a0, \pid
    mv      a1, \status
    li      a2, \opts
    li      a3, 0
    li      a7, __NR_wait4
    ecall
    .endm

    .section .rodata
    .align 2
    .globl wait_probe_start, wait_probe_end
    .globl wait_probe_parent_first, wait_probe_child_first
    .globl wait_probe_parent_fault, wait_probe_parent_orphans
    .globl wait_probe_fork, wait_probe_fork_oom, wait_probe_exec_errors
    .globl wait_probe_exec
    .globl wait_probe_pgrp, wait_probe_signal
    .globl wait_probe_child, wait_probe_fault
wait_probe_start:
wait_probe_parent_first:
    addi    sp, sp, -16
    li      t0, -1
    sd      t0, 0(sp)
    probe_action WAIT_PROBE_SPAWN
    blez    a0, .Lfail
    mv      s0, a0
    li      s1, -1

    wait4   s1, sp, 2           /* 尚未实现的选项。 */
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
    addi    t1, s0, 1
    wait4   t1, sp              /* 有活子进程，但是 PID 不匹配。 */
    li      t0, -ECHILD
    bne     a0, t0, .Lfail
    wait4   s1, sp, WNOHANG
    bnez    a0, .Lfail
    ld      t0, 0(sp)
    bne     t0, s1, .Lfail      /* 无退出状态时不写用户缓冲区。 */

    wait4   s0, sp
    bne     a0, s0, .Lfail
    lw      t0, 0(sp)
    li      t1, WAIT_PROBE_EXIT_STATUS
    bne     t0, t1, .Lfail
    lw      t0, 4(sp)
    bne     t0, s1, .Lfail      /* wait4 只写 4 字节状态。 */
    wait4   s1, zero
    li      t0, -ECHILD
    bne     a0, t0, .Lfail
    j       .Ldone

wait_probe_child_first:
    addi    sp, sp, -16
    li      s1, -1
    probe_action WAIT_PROBE_SPAWN_EXITED
    blez    a0, .Lfail
    mv      s0, a0
    wait4   s1, sp, WNOHANG
    bne     a0, s0, .Lfail
    lw      t0, 0(sp)
    li      t1, WAIT_PROBE_EXIT_STATUS
    bne     t0, t1, .Lfail

    probe_action WAIT_PROBE_SPAWN_EXITED
    blez    a0, .Lfail
    mv      s0, a0
    li      t1, 1               /* 空页保留，状态地址无效。 */
    wait4   s0, t1
    li      t0, -EFAULT
    bne     a0, t0, .Lfail
    wait4   s0, zero            /* 写回失败时子进程也已回收。 */
    li      t0, -ECHILD
    bne     a0, t0, .Lfail

    probe_action WAIT_PROBE_SPAWN_EXITED
    blez    a0, .Lfail
    mv      s0, a0
    wait4   s0, zero
    bne     a0, s0, .Lfail
    j       .Ldone

wait_probe_parent_fault:
    addi    sp, sp, -16
    probe_action WAIT_PROBE_SPAWN_FAULT
    blez    a0, .Lfail
    mv      s0, a0
    wait4   s0, sp
    bne     a0, s0, .Lfail
    lw      t0, 0(sp)
    li      t1, SIGTRAP
    bne     t0, t1, .Lfail
    j       .Ldone

wait_probe_exec:
    addi    sp, sp, -32
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lexec_init
    mv      s0, a0
    wait4   s0, sp
    bne     a0, s0, .Lfail
    lw      t0, 0(sp)
    bnez    t0, .Lfail
    j       .Ldone
.Lexec_init:
    /* 自测在 UART 启用前运行，以空文件作为 stdin 使 shell 读到 EOF。 */
    li      a0, AT_FDCWD
    la      a1, .Lempty_stdin
    li      a2, O_RDONLY|O_CREAT
    li      a3, 0600
    li      a7, __NR_openat
    ecall
    bnez    a0, .Lfail
    li      a0, AT_FDCWD
    la      a1, .Lconsole
    li      a2, O_WRONLY
    li      a7, __NR_openat
    ecall
    li      t0, 1
    bne     a0, t0, .Lfail
    li      a0, AT_FDCWD
    la      a1, .Lconsole
    li      a2, O_WRONLY
    li      a7, __NR_openat
    ecall
    li      t0, 2
    bne     a0, t0, .Lfail
    la      a0, .Linit_path
    sd      a0, 0(sp)
    sd      zero, 8(sp)
    mv      a1, sp
    li      a2, 0
    li      a7, __NR_execve
    ecall
    j       .Lfail

    .globl wait_probe_pipes
wait_probe_pipes:
    /* 第二个 int 落在未映射页，失败时第一个 int 和 fd 表都应保持原样。 */
    addi    sp, sp, -16
    li      t0, 123
    sw      t0, 12(sp)
    addi    a0, sp, 12
    li      a1, 0
    li      a7, __NR_pipe2
    ecall
    li      t0, -EFAULT
    bne     a0, t0, .Lfail
    lw      t0, 12(sp)
    li      t1, 123
    bne     t0, t1, .Lfail
    /* 用户缓冲区的最后四字节可访问。短写和短读都只提交已复制的数据。 */
    mv      a0, sp
    li      a1, 0
    li      a7, __NR_pipe2
    ecall
    bnez    a0, .Lfail
    lw      a0, 4(sp)
    addi    a1, sp, 12
    li      a2, 8
    li      a7, __NR_write
    ecall
    li      t0, 4
    bne     a0, t0, .Lfail
    lw      a0, 4(sp)
    li      a2, 4
    ecall
    bne     a0, t0, .Lfail
    sw      zero, 12(sp)
    lw      a0, 0(sp)
    li      a2, 8
    li      a7, __NR_read
    ecall
    bne     a0, t0, .Lfail
    lw      a0, 0(sp)
    li      a2, 4
    ecall
    bne     a0, t0, .Lfail
    lw      t1, 12(sp)
    li      t0, 123
    bne     t1, t0, .Lfail
    lw      a0, 0(sp)
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail
    lw      a0, 4(sp)
    ecall
    bnez    a0, .Lfail
    la      s0, .Lpipes
    j       .Lrun_test

    .globl wait_probe_commands
wait_probe_commands:
    addi    sp, sp, -16
    la      s0, .Lcommands
    j       .Lrun_test

    .globl wait_probe_dirs
wait_probe_dirs:
    addi    sp, sp, -32
    la      s0, .Ldirs
    la      t0, .Ldirs_writable
    sd      s0, 8(sp)
    sd      t0, 16(sp)
    sd      zero, 24(sp)
    addi    s1, sp, 8
    j       .Lrun_test_argv

    .globl wait_probe_signals
wait_probe_signals:
    addi    sp, sp, -16
    la      s0, .Lsignals
    j       .Lrun_test

    .globl wait_probe_libc
wait_probe_libc:
    addi    sp, sp, -16
    la      s0, .Llibc
    j       .Lrun_test

    .globl wait_probe_time
wait_probe_time:
    addi    sp, sp, -16
    la      s0, .Ltime
    j       .Lrun_test

    .globl wait_probe_rusage
wait_probe_rusage:
    addi    sp, sp, -16
    la      s0, .Lrusage
    j       .Lrun_test

    .globl wait_probe_poll
wait_probe_poll:
    addi    sp, sp, -16
    la      s0, .Lpoll
    j       .Lrun_test

    .globl wait_probe_proc
wait_probe_proc:
    addi    sp, sp, -16
    la      s0, .Lproc
    j       .Lrun_test

    .globl wait_probe_udp
wait_probe_udp:
    addi    sp, sp, -16
    la      s0, .Ludp
    j       .Lrun_test

    .globl wait_probe_icmp
wait_probe_icmp:
    addi    sp, sp, -16
    la      s0, .Licmp
    j       .Lrun_test

    .globl wait_probe_udp_network
wait_probe_udp_network:
    addi    sp, sp, -16
    la      s0, .Ludp_network
    j       .Lrun_test

    .globl wait_probe_tools
wait_probe_tools:
    addi    sp, sp, -16
    la      s0, .Ltools
.Lrun_test:
    li      s1, 0
.Lrun_test_argv:
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lexec_test
    mv      s0, a0
    wait4   s0, sp
    bne     a0, s0, .Lfail
    lw      t0, 0(sp)
    bnez    t0, .Lfail
    j       .Ldone
.Lexec_test:
    mv      a0, s0
    mv      a1, s1
    li      a2, 0
    li      a7, __NR_execve
    ecall
    j       .Lfail

wait_probe_exec_errors:
    addi    sp, sp, -288
    li      s1, 0x1234
    sd      s1, 0(sp)
    li      a7, __NR_execve
    la      a0, .Ltruncated
    li      a1, 0
    li      a2, 0
    ecall
    li      t0, -ENOEXEC
    bne     a0, t0, .Lfail
    la      a0, .Lmissing
    ecall
    li      t0, -ENOENT
    bne     a0, t0, .Lfail
    li      a0, 1
    ecall
    li      t0, -EFAULT
    bne     a0, t0, .Lfail
    la      s0, .Lchild_path
    mv      a0, s0
    li      a2, 1
    ecall
    li      t0, -EFAULT
    bne     a0, t0, .Lfail
    mv      a0, s0
    li      a2, 0
    addi    a1, sp, 8
    li      t0, 1
    sd      t0, 0(a1)          /* 无效 argv[0]。 */
    ecall
    li      t0, -EFAULT
    bne     a0, t0, .Lfail
    mv      t0, a1
    li      t1, 33
.Lfill_argv:
    sd      s0, 0(t0)
    addi    t0, t0, 8
    addi    t1, t1, -1
    bnez    t1, .Lfill_argv
    sd      zero, 0(t0)
    mv      a0, s0
    ecall
    li      t0, -E2BIG
    bne     a0, t0, .Lfail
    ld      t0, 0(sp)
    bne     t0, s1, .Lfail
    j       .Ldone

    .macro fd_open path, flags, dirfd=AT_FDCWD
    li      a0, \dirfd
    la      a1, \path
    li      a2, (\flags)
    li      a3, 0600
    li      a7, __NR_openat
    ecall
    .endm

    .macro expect_result result
    li      t0, \result
    bne     a0, t0, .Lfail
    .endm

    .macro tty_read dst, count, result
    li      a0, 0
    mv      a1, \dst
    li      a2, \count
    li      a7, __NR_read
    ecall
    expect_result \result
    .endm

    .globl wait_probe_tty
wait_probe_tty:
    addi    sp, sp, -16
    fd_open .Lconsole, O_RDONLY
    expect_result 0
    /* 输入队列已有 "abc^D"、空行、空 EOF 和 "Z\n"。 */
    tty_read zero, 1, -EFAULT
    tty_read sp, 2, 2
    lhu     t1, 0(sp)
    li      t0, 0x6261
    bne     t0, t1, .Lfail
    tty_read sp, 1, 1           /* 返回 c 的同一次 read 消耗行尾 ^D。 */
    lbu     t1, 0(sp)
    li      t0, 'c'
    bne     t0, t1, .Lfail
    tty_read sp, 8, 1
    lbu     t1, 0(sp)
    li      t0, 10
    bne     t0, t1, .Lfail
    tty_read sp, 0, 0
    tty_read sp, 8, 0
    tty_read sp, 8, 2
    lhu     t1, 0(sp)
    li      t0, 0x0a5a
    bne     t0, t1, .Lfail

    /* 'u' 仍在编辑缓冲区，只有换行提交后才能读到。 */
    li      a0, 0
    li      a1, F_SETFL
    li      a2, O_NONBLOCK
    li      a7, __NR_fcntl
    ecall
    expect_result 0
    tty_read sp, 8, -EAGAIN
    probe_action WAIT_PROBE_TTY_NEWLINE
    tty_read sp, 8, 2
    lhu     t1, 0(sp)
    li      t0, 0x0a75
    bne     t0, t1, .Lfail
    tty_read sp, 8, -EAGAIN
    probe_action WAIT_PROBE_TTY_TX
    j       .Ldone

    .globl wait_probe_files
wait_probe_files:
    /* 截短失败后，下一次成功打开仍应取得 fd 0。 */
    fd_open .Ltruncated, O_WRONLY|O_TRUNC
    expect_result -EIO

    /* 栈顶之后无映射。跨页复制只提交前两个字节。 */
    addi    s1, sp, -2
    addi    sp, sp, -1024
    li      t0, 0x4241
    sh      t0, 0(s1)
    fd_open .Lrelative_file, O_CREAT|O_EXCL|O_WRONLY
    expect_result 0
    fd_open .Lrelative_file, O_RDONLY, 0
    expect_result -ENOTDIR
    fd_open .Lrelative_file, O_RDONLY, 17
    expect_result -EBADF
    li      a0, 0
    mv      a1, s1
    li      a2, 4
    li      a7, __NR_read
    ecall
    expect_result -EBADF
    li      a0, 0
    li      a7, __NR_write
    ecall
    expect_result 2
    li      a0, 0
    li      a1, 0
    ecall
    expect_result -EFAULT
    li      a0, 0
    mv      a1, sp
    li      a2, 700
    ecall                       /* 一次写入跨多个内核中转缓冲。 */
    expect_result 700
    li      a0, 0
    li      a7, __NR_close
    ecall
    expect_result 0
    li      a0, 0
    ecall
    expect_result -EBADF

    li      a0, AT_FDCWD
    li      a1, 1
    li      a2, O_RDONLY
    li      a7, __NR_openat
    ecall
    expect_result -EFAULT
    fd_open .Labsolute_file, O_RDONLY, 99
    expect_result 0
    li      a0, 0
    li      a1, 0
    li      a2, 0
    li      a7, __NR_read
    ecall
    expect_result 0
    li      a0, 0
    li      a2, 4
    ecall
    expect_result -EFAULT
    li      a0, 0
    mv      a1, s1
    sh      zero, 0(s1)
    ecall
    expect_result 2
    lhu     t0, 0(s1)
    li      t1, 0x4241
    bne     t0, t1, .Lfail
    li      a0, 0
    mv      a1, sp
    li      a2, 710
    ecall
    expect_result 700
    li      a0, 0
    ecall
    expect_result 0
    li      a0, 0
    li      a7, __NR_write
    ecall
    expect_result -EBADF

    /* 表满的 openat 不能创建新文件，也不能截断旧文件。 */
    li      s2, 1
.Lfill_fds:
    fd_open .Labsolute_file, O_RDONLY
    bne     a0, s2, .Lfail
    addi    s2, s2, 1
    li      t0, FD_MAX
    blt     s2, t0, .Lfill_fds
    fd_open .Labsolute_file, O_WRONLY|O_TRUNC
    expect_result -EMFILE
    fd_open .Lmissing, O_WRONLY|O_CREAT
    expect_result -EMFILE
    li      a0, 1
    li      a7, __NR_close
    ecall
    expect_result 0
    fd_open .Lmissing, O_RDONLY
    expect_result -ENOENT
    fd_open .Labsolute_file, O_RDONLY
    expect_result 1
    mv      a1, sp
    li      a2, 2
    li      a7, __NR_read
    ecall
    expect_result 2
    lhu     t0, 0(sp)
    li      t1, 0x4241
    bne     t0, t1, .Lfail
    j       .Ldone              /* 让 exit 释放所有打开文件。 */

wait_probe_fork_oom:
    li      a7, __NR_clone
    li      a0, SIGCHLD
    li      a1, 0
    ecall
    li      t0, -ENOMEM
    bne     a0, t0, .Lfail
    addi    sp, sp, -16
    sd      t0, 0(sp)
    li      s0, -1
    wait4   s0, zero, WNOHANG
    li      t0, -ECHILD
    bne     a0, t0, .Lfail
    la      a0, .Lchild_path
    li      a1, 0
    li      a2, 0
    li      a7, __NR_execve
    ecall
    ld      t0, 0(sp)          /* 内存不足返回原入口之后，旧栈仍可读写。 */
    bne     a0, t0, .Lfail
    sd      zero, 0(sp)
    j       .Ldone

wait_probe_fork:
    addi    sp, sp, -32
    li      a7, __NR_getpid
    ecall
    mv      s1, a0
    li      s2, FORK_PROBE_ROUNDS

    li      a7, __NR_clone
    li      a0, SIGCHLD
    mv      a1, sp              /* 自定义子栈超出当前 fork 子集。 */
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
    li      a0, 0x111           /* CLONE_VM | SIGCHLD */
    li      a1, 0
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
.Lfork_round:
    sd      s2, 0(sp)
    li      s3, 0x1234
    sd      s3, 8(sp)
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    beqz    a0, .Lfork_child
    bltz    a0, .Lfail
    mv      s0, a0
    beq     s0, s1, .Lfail
    andi    t0, s2, 1
    beqz    t0, .Luser_store
    mv      a0, sp              /* copy_to_user 是 fork 后对共享栈的第一次写。 */
    addi    a1, sp, 8
    li      a2, 8
    li      a7, __NR_test_copy
    ecall
    bnez    a0, .Lfail
    j       .Lfork_wait
.Luser_store:
    sd      s3, 0(sp)           /* 父进程直接写，期间没有切换页表。 */
.Lfork_wait:
    addi    s4, sp, 16
    wait4   s0, s4
    bne     a0, s0, .Lfail
    andi    t0, s0, 63
    ori     t0, t0, 64
    slli    t0, t0, 8
    lw      t1, 0(s4)
    bne     t0, t1, .Lfail
    ld      t0, 0(sp)
    bne     t0, s3, .Lfail
    addi    s2, s2, -1
    bnez    s2, .Lfork_round
    j       .Ldone
.Lfork_child:
    ld      t0, 0(sp)
    bne     t0, s2, .Lfail      /* 仍读到 fork 时的栈内容。 */
    sd      zero, 0(sp)
    li      a7, __NR_getpid
    ecall
    beq     a0, s1, .Lfail
    andi    a0, a0, 63
    ori     a0, a0, 64
    j       .Lexit

    .macro do_mmap addr, len, prot, flags, fd=-1, off=0
    mv      a0, \addr
    li      a1, \len
    li      a2, (\prot)
    li      a3, (\flags)
    li      a4, \fd
    li      a5, \off
    li      a7, __NR_mmap
    ecall
    .endm

    .globl wait_probe_mmap
wait_probe_mmap:
    addi    sp, sp, -16
    do_mmap zero, 0, PROT_READ, MAP_PRIVATE|MAP_ANONYMOUS
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ, MAP_PRIVATE
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ, MAP_SHARED|MAP_ANONYMOUS
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ, MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ, MAP_PRIVATE|MAP_ANONYMOUS|0x100
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ, MAP_PRIVATE|MAP_ANONYMOUS, 0, 0
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ, MAP_PRIVATE|MAP_ANONYMOUS, -1, WAIT_PROBE_PAGE_BYTES
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    expect_result -EINVAL
    do_mmap zero, WAIT_PROBE_PAGE_BYTES, PROT_READ|0x8, MAP_PRIVATE|MAP_ANONYMOUS
    expect_result -EINVAL
    do_mmap zero, -1, PROT_READ, MAP_PRIVATE|MAP_ANONYMOUS
    expect_result -ENOMEM

    li      a0, WAIT_PROBE_PAGE_BYTES
    li      a1, 0
    li      a7, __NR_munmap
    ecall
    expect_result -EINVAL
    li      a0, WAIT_PROBE_PAGE_BYTES + 1
    li      a1, WAIT_PROBE_PAGE_BYTES
    li      a7, __NR_munmap
    ecall
    expect_result -EINVAL
    li      a0, WAIT_PROBE_PAGE_BYTES
    li      a1, -1
    li      a7, __NR_munmap
    ecall
    expect_result -EINVAL

    do_mmap zero, 2 * WAIT_PROBE_PAGE_BYTES + 1, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    blez    a0, .Lfail
    li      t0, WAIT_PROBE_PAGE_BYTES - 1
    and     t0, a0, t0
    bnez    t0, .Lfail
    mv      s0, a0
    li      t0, WAIT_PROBE_PAGE_BYTES
    add     s1, s0, t0
    add     s2, s1, t0
    li      t0, 0x11
    sd      t0, 0(s0)
    sd      t0, -8(s1)
    li      t0, 0x22
    sd      t0, 0(s1)
    li      t0, 0x33
    sd      t0, 0(s2)

    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lmmap_cow_child
    mv      s3, a0
    wait4   s3, sp
    bne     a0, s3, .Lfail
    lw      t0, 0(sp)
    bnez    t0, .Lfail
    ld      t0, 0(s0)
    li      t1, 0x11
    bne     t0, t1, .Lfail
    ld      t0, 0(s2)
    li      t1, 0x33
    bne     t0, t1, .Lfail
    li      t0, 0x55
    sd      t0, 0(s0)

    mv      a0, s1
    li      a1, WAIT_PROBE_PAGE_BYTES
    li      a7, __NR_munmap
    ecall
    bnez    a0, .Lfail
    ld      t0, 0(s0)
    li      t1, 0x55
    bne     t0, t1, .Lfail
    li      t0, 0x66
    sd      t0, 0(s2)
    ld      t1, 0(s2)
    bne     t0, t1, .Lfail

    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lmmap_fault_child
    mv      s3, a0
    wait4   s3, sp
    bne     a0, s3, .Lfail
    lw      t0, 0(sp)
    li      t1, SIGSEGV
    bne     t0, t1, .Lfail

    mv      a0, s0
    li      a1, 3 * WAIT_PROBE_PAGE_BYTES
    li      a7, __NR_munmap
    ecall
    bnez    a0, .Lfail
    la      s0, .Lmmap
    j       .Lrun_test

.Lmmap_cow_child:
    ld      t0, 0(s0)
    li      t1, 0x11
    bne     t0, t1, .Lfail
    li      t0, 0xaa
    sd      t0, 0(s0)
    li      t0, 0xcc
    sd      t0, 0(s2)
    ld      t1, 0(s0)
    li      t0, 0xaa
    bne     t0, t1, .Lfail
    li      a0, 0
    j       .Lexit

.Lmmap_fault_child:
    ld      t0, 0(s1)
    j       .Lfail

    .globl wait_probe_cwd
wait_probe_cwd:
    addi    sp, sp, -80
    li      a0, 0
    li      a1, 16
    li      a7, __NR_getcwd
    ecall
    expect_result -EFAULT
    mv      a0, sp
    li      a1, 1
    li      a7, __NR_getcwd
    ecall
    expect_result -ERANGE
    mv      a0, sp
    li      a1, 16
    li      a7, __NR_getcwd
    ecall
    expect_result 2
    lhu     t0, 0(sp)
    li      t1, 0x002f
    bne     t0, t1, .Lfail

    li      a0, 1
    li      a7, __NR_chdir
    ecall
    expect_result -EFAULT
    la      a0, .Lempty_str
    li      a7, __NR_chdir
    ecall
    expect_result -ENOENT
    la      a0, .Lmissing
    li      a7, __NR_chdir
    ecall
    expect_result -ENOENT
    la      a0, .Linit_path
    li      a7, __NR_chdir
    ecall
    expect_result -ENOTDIR
    la      a0, .Ldisk_bin
    li      a7, __NR_chdir
    ecall
    expect_result 0
    mv      a0, sp
    li      a1, 9
    li      a7, __NR_getcwd
    ecall
    expect_result -ERANGE
    mv      a0, sp
    li      a1, 10
    li      a7, __NR_getcwd
    ecall
    expect_result 10
    lbu     t0, 6(sp)
    li      t1, 'b'
    bne     t0, t1, .Lfail
    lbu     t0, 9(sp)
    bnez    t0, .Lfail

    fd_open .Ldot, O_WRONLY
    expect_result -EISDIR
    fd_open .Linit_path, O_RDONLY|O_DIRECTORY
    expect_result -ENOTDIR
    fd_open .Ltmp_dir, O_RDONLY|O_CREAT|O_DIRECTORY
    expect_result -EINVAL
    fd_open .Ltmp_dir, O_RDONLY|O_DIRECTORY
    expect_result 0
    li      a0, 0
    mv      a1, sp
    li      a2, 1
    li      a7, __NR_read
    ecall
    expect_result -EISDIR
    li      a0, 0
    mv      a1, sp
    li      a2, 0
    li      a7, __NR_read
    ecall
    expect_result -EISDIR
    li      a0, 0
    mv      a1, sp
    li      a2, 1
    li      a7, __NR_write
    ecall
    expect_result -EBADF

    fd_open .Lrel_name, O_CREAT|O_EXCL|O_RDWR, 0
    expect_result 1
    li      a0, 1
    li      a7, __NR_fchdir
    ecall
    expect_result -ENOTDIR
    li      a0, 9
    li      a7, __NR_fchdir
    ecall
    expect_result -EBADF
    li      a0, 1
    li      a7, __NR_close
    ecall
    expect_result 0
    fd_open .Lrel_name, O_RDONLY
    expect_result -ENOENT

    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lcwd_child
    mv      s0, a0
    wait4   s0, sp
    bne     a0, s0, .Lfail
    lw      t0, 0(sp)
    li      t1, (42 << 8)
    beq     t0, t1, .Lcwd_reaped
    li      t1, (73 << 8)
    bne     t0, t1, .Lfail
.Lcwd_reaped:
    mv      a0, sp
    li      a1, 16
    li      a7, __NR_getcwd
    ecall
    expect_result 10
    lbu     t0, 6(sp)
    li      t1, 'b'
    bne     t0, t1, .Lfail
    j       .Ldone

.Lcwd_child:
    mv      a0, sp
    li      a1, 16
    li      a7, __NR_getcwd
    ecall
    expect_result 10
    li      a0, 0
    li      a7, __NR_fchdir
    ecall
    expect_result 0
    mv      a0, sp
    li      a1, 16
    li      a7, __NR_getcwd
    ecall
    expect_result 5
    fd_open .Lrel_name, O_RDONLY
    expect_result 1
    la      a0, .Ldisk_up
    li      a7, __NR_chdir
    ecall
    expect_result 0
    mv      a0, sp
    li      a1, 16
    li      a7, __NR_getcwd
    ecall
    expect_result 2
    la      a0, .Ldisk_bin
    li      a7, __NR_chdir
    ecall
    expect_result 0
    la      a0, .Ldot
    li      a1, 0
    li      a2, 0
    li      a7, __NR_execve
    ecall
    expect_result -EACCES
    la      a0, .Lrel_child
    la      t0, .Larg_42
    la      t1, .Lenv_minux
    sd      a0, 32(sp)
    sd      t0, 40(sp)
    sd      zero, 48(sp)
    sd      t1, 56(sp)
    sd      zero, 64(sp)
    addi    a1, sp, 32
    addi    a2, sp, 56
    li      a7, __NR_execve
    ecall
    j       .Lfail

    .globl wait_probe_getdents
wait_probe_getdents:
    addi    sp, sp, -272
    li      a0, 99
    mv      a1, sp
    li      a2, 64
    li      a7, __NR_getdents64
    ecall
    expect_result -EBADF

    fd_open .Linit_path, O_RDONLY
    expect_result 0
    li      a0, 0
    mv      a1, sp
    li      a2, 64
    li      a7, __NR_getdents64
    ecall
    expect_result -ENOTDIR
    li      a0, 0
    li      a7, __NR_close
    ecall
    expect_result 0

    fd_open .Ldisk_bin, O_RDONLY|O_DIRECTORY
    expect_result 0
    li      a0, 0
    li      a1, 0
    li      a2, 64
    li      a7, __NR_getdents64
    ecall
    expect_result -EFAULT
    li      a0, 0
    mv      a1, sp
    li      a2, 23
    li      a7, __NR_getdents64
    ecall
    expect_result -EINVAL

    /* 逐条分批读取 /disk/bin："." (24B)、".." (24B)、"child" (32B)。 */
    li      a0, 0
    mv      a1, sp
    li      a2, 24
    li      a7, __NR_getdents64
    ecall
    expect_result 24
    ld      t0, 0(sp)
    beqz    t0, .Lfail
    lhu     t0, 16(sp)
    li      t1, 24
    bne     t0, t1, .Lfail
    lbu     t0, 18(sp)
    li      t1, DT_DIR
    bne     t0, t1, .Lfail
    lbu     t0, 19(sp)
    li      t1, '.'
    bne     t0, t1, .Lfail
    lbu     t0, 20(sp)
    bnez    t0, .Lfail

    li      a0, 0
    mv      a1, sp
    li      a2, 24
    li      a7, __NR_getdents64
    ecall
    expect_result 24
    ld      t0, 0(sp)
    li      t1, 2
    bne     t0, t1, .Lfail
    lbu     t0, 18(sp)
    li      t1, DT_DIR
    bne     t0, t1, .Lfail
    lbu     t0, 19(sp)
    li      t1, '.'
    bne     t0, t1, .Lfail
    lbu     t0, 20(sp)
    bne     t0, t1, .Lfail
    lbu     t0, 21(sp)
    bnez    t0, .Lfail

    li      a0, 0
    mv      a1, sp
    li      a2, 24
    li      a7, __NR_getdents64
    ecall
    expect_result -EINVAL

    /* fork 后子进程与父进程共享打开目录的游标。 */
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lgetdents_child
    mv      s0, a0
    addi    t2, sp, 256
    wait4   s0, t2
    bne     a0, s0, .Lfail
    lw      t0, 256(sp)
    bnez    t0, .Lfail
    li      a0, 0
    mv      a1, sp
    li      a2, 32
    li      a7, __NR_getdents64
    ecall
    expect_result 0
    li      a0, 0
    li      a7, __NR_close
    ecall
    expect_result 0

    fd_open .Lslash_dir, O_RDONLY|O_DIRECTORY
    expect_result 0
    li      a0, 0
    mv      a1, sp
    li      a2, 256
    li      a7, __NR_getdents64
    ecall
    blez    a0, .Lfail
    mv      s1, a0
    li      s2, 0
    li      s3, 0
.Lscan_root:
    add     s4, sp, s2
    ld      t0, 0(s4)
    beqz    t0, .Lfail
    lhu     t1, 16(s4)
    li      t2, 24
    bltu    t1, t2, .Lfail
    andi    t2, t1, 7
    bnez    t2, .Lfail
    sub     t2, s1, s2
    bgtu    t1, t2, .Lfail
    lbu     t0, 19(s4)
    li      t2, 'd'
    bne     t0, t2, .Lcheck_init
    lbu     t0, 20(s4)
    li      t2, 'i'
    bne     t0, t2, .Lcheck_init
    lbu     t0, 21(s4)
    li      t2, 's'
    bne     t0, t2, .Lcheck_init
    lbu     t0, 22(s4)
    li      t2, 'k'
    bne     t0, t2, .Lcheck_init
    lbu     t0, 23(s4)
    bnez    t0, .Lcheck_init
    lbu     t0, 18(s4)
    li      t2, DT_DIR
    bne     t0, t2, .Lfail
    ori     s3, s3, 1
    j       .Lnext_ent
.Lcheck_init:
    lbu     t0, 19(s4)
    li      t2, 'i'
    bne     t0, t2, .Lnext_ent
    lbu     t0, 20(s4)
    li      t2, 'n'
    bne     t0, t2, .Lnext_ent
    lbu     t0, 21(s4)
    li      t2, 'i'
    bne     t0, t2, .Lnext_ent
    lbu     t0, 22(s4)
    li      t2, 't'
    bne     t0, t2, .Lnext_ent
    lbu     t0, 23(s4)
    bnez    t0, .Lnext_ent
    lbu     t0, 18(s4)
    li      t2, DT_REG
    bne     t0, t2, .Lfail
    ori     s3, s3, 2
.Lnext_ent:
    add     s2, s2, t1
    bltu    s2, s1, .Lscan_root
    li      t0, 3
    bne     s3, t0, .Lfail
    li      a0, 0
    mv      a1, sp
    li      a2, 256
    li      a7, __NR_getdents64
    ecall
    expect_result 0
    j       .Ldone

.Lgetdents_child:
    li      a0, 0
    mv      a1, sp
    li      a2, 32
    li      a7, __NR_getdents64
    ecall
    expect_result 32
    lhu     t0, 16(sp)
    li      t1, 32
    bne     t0, t1, .Lfail
    lbu     t0, 18(sp)
    li      t1, DT_REG
    bne     t0, t1, .Lfail
    lbu     t0, 19(sp)
    li      t1, 'c'
    bne     t0, t1, .Lfail
    lbu     t0, 23(sp)
    li      t1, 'd'
    bne     t0, t1, .Lfail
    lbu     t0, 24(sp)
    bnez    t0, .Lfail
    li      a0, 0
    j       .Lexit

wait_probe_pgrp:
    addi    sp, sp, -32
    li      a7, __NR_getpid
    ecall
    blez    a0, .Lfail
    mv      s0, a0              /* s0 = 父进程自身 PID 与初始 PGID。 */

    li      a0, 0
    li      a7, __NR_getpgid
    ecall
    bne     a0, s0, .Lfail
    mv      a0, s0
    li      a7, __NR_getpgid
    ecall
    bne     a0, s0, .Lfail

    li      a0, -1
    li      a7, __NR_getpgid
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
    li      a0, 0x7ffff
    li      a7, __NR_getpgid
    ecall
    li      t0, -ESRCH
    bne     a0, t0, .Lfail

    li      a0, -1
    li      a1, 0
    li      a7, __NR_setpgid
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
    li      a0, 0
    li      a1, -1
    li      a7, __NR_setpgid
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
    li      a0, 0x7ffff
    li      a1, 0
    li      a7, __NR_setpgid
    ecall
    li      t0, -ESRCH
    bne     a0, t0, .Lfail
    li      a0, 0
    li      a1, 0x7ffff
    li      a7, __NR_setpgid
    ecall
    li      t0, -EPERM
    bne     a0, t0, .Lfail

    /* 派生 c1 与 c2：继承父 PGID，再由父进程建组 s1 并将 c2 并入该组。 */
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lpgrp_c1
    mv      s1, a0

    mv      a0, s1
    li      a7, __NR_getpgid
    ecall
    bne     a0, s0, .Lfail
    mv      a0, s1
    li      a1, 0
    li      a7, __NR_setpgid
    ecall
    bnez    a0, .Lfail
    mv      a0, s1
    li      a7, __NR_getpgid
    ecall
    bne     a0, s1, .Lfail

    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lpgrp_c2
    mv      s2, a0

    mv      a0, s2
    mv      a1, s1
    li      a7, __NR_setpgid
    ecall
    bnez    a0, .Lfail
    mv      a0, s2
    li      a7, __NR_getpgid
    ecall
    bne     a0, s1, .Lfail

    /* 两个子进程均已离开父进程组，按 pid=0 等待同组子进程应立即返回 -ECHILD。 */
    li      s3, 0
    wait4   s3, sp
    li      t0, -ECHILD
    bne     a0, t0, .Lfail

    neg     s3, s1
    wait4   s3, sp
    bne     a0, s1, .Lfail
    lw      t0, 0(sp)
    li      t1, (11 << 8)
    bne     t0, t1, .Lfail

    /* 组长 c1 已回收后，c2 仍持有该 PGID，但查询 c1 本身应返回 -ESRCH。 */
    mv      a0, s1
    li      a7, __NR_getpgid
    ecall
    li      t0, -ESRCH
    bne     a0, t0, .Lfail
    mv      a0, s2
    li      a7, __NR_getpgid
    ecall
    bne     a0, s1, .Lfail

    wait4   s3, sp
    bne     a0, s2, .Lfail
    lw      t0, 0(sp)
    li      t1, (22 << 8)
    bne     t0, t1, .Lfail

    wait4   s3, sp
    li      t0, -ECHILD
    bne     a0, t0, .Lfail

    /* 组内成员全部回收后，该 PGID 不再存在，不得再并入。 */
    li      a0, 0
    mv      a1, s1
    li      a7, __NR_setpgid
    ecall
    li      t0, -EPERM
    bne     a0, t0, .Lfail

    /* 派生 c3：父进程阻塞在 wait4(0) 时 c3 自建进程组并 execve，唤醒父进程返回 -ECHILD。 */
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lpgrp_c3
    mv      s3, a0

    li      s4, 0
    wait4   s4, sp
    li      t0, -ECHILD
    bne     a0, t0, .Lfail

    /* c3 已完成 execve，父进程再修改其 PGID 应返回 -EACCES。 */
    mv      a0, s3
    mv      a1, s3
    li      a7, __NR_setpgid
    ecall
    li      t0, -EACCES
    bne     a0, t0, .Lfail

    neg     s4, s3
    wait4   s4, sp
    bne     a0, s3, .Lfail
    lw      t0, 0(sp)
    li      t1, (42 << 8)
    beq     t0, t1, .Ldone
    li      t1, (73 << 8)
    bne     t0, t1, .Lfail
    j       .Ldone

.Lpgrp_c1:
    li      a0, 11
    j       .Lexit
.Lpgrp_c2:
    li      a0, 22
    j       .Lexit
.Lpgrp_c3:
    li      a0, 0
    li      a1, 0
    li      a7, __NR_setpgid
    ecall
    bnez    a0, .Lfail
    la      a0, .Lchild_path
    sd      a0, 0(sp)
    sd      zero, 8(sp)
    mv      a1, sp
    li      a2, 0
    li      a7, __NR_execve
    ecall
    j       .Lfail

wait_probe_signal:
    /* 0(sp): act(24B), 24(sp): oldact(24B), 48(sp): set/fds(8B), 56(sp): status(4B) */
    addi    sp, sp, -64
    li      a7, __NR_getpid
    ecall
    blez    a0, .Lfail
    mv      s0, a0

    /* rt_sigaction 参数、SIGKILL/SIGSTOP 保护与坏地址回滚检查。 */
    li      a0, SIGINT
    li      a1, 0
    addi    a2, sp, 24
    li      a3, 4
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      a0, 0
    li      a1, 0
    addi    a2, sp, 24
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      a0, 65
    li      a1, 0
    addi    a2, sp, 24
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      t0, -1
    sd      t0, 24(sp)
    li      a0, SIGKILL
    li      a1, 0
    addi    a2, sp, 24
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail
    ld      t0, 24(sp)
    bnez    t0, .Lfail

    li      t0, 1               /* SIG_IGN */
    sd      t0, 0(sp)
    sd      zero, 8(sp)
    sd      zero, 16(sp)
    li      a0, SIGKILL
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      a0, SIGSTOP
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      t0, 0x10000         /* 尚未支持的用户态处理函数地址。 */
    sd      t0, 0(sp)
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      t0, 1
    sd      t0, 0(sp)
    sd      t0, 8(sp)           /* 非零 sa_flags。 */
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail
    sd      zero, 8(sp)

    li      a0, SIGINT
    li      a1, 1
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EFAULT
    bne     a0, t0, .Lfail

    /* oldact 地址无效时不得提交新的 SIG_IGN。 */
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 1
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    li      t0, -EFAULT
    bne     a0, t0, .Lfail

    li      t0, -1
    sd      t0, 24(sp)
    li      a0, SIGINT
    li      a1, 0
    addi    a2, sp, 24
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail
    ld      t0, 24(sp)
    bnez    t0, .Lfail

    /* act 与 oldact 同址：写入 SIG_IGN 并读出先前的 SIG_DFL(0)。 */
    li      a0, SIGINT
    mv      a1, sp
    mv      a2, sp
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail
    ld      t0, 0(sp)
    bnez    t0, .Lfail

    sd      zero, 0(sp)
    li      a0, SIGINT
    mv      a1, sp
    addi    a2, sp, 24
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail
    ld      t0, 24(sp)
    li      t1, 1
    bne     t0, t1, .Lfail

    /* rt_sigprocmask 参数检查、SIGKILL/SIGSTOP 剥离与阻塞挂起后改 SIG_IGN 丢弃。 */
    li      a0, SIG_BLOCK
    li      a1, 0
    addi    a2, sp, 48
    li      a3, 16
    li      a7, __NR_rt_sigprocmask
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      a0, 99
    addi    a1, sp, 48
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      t0, -1
    sd      t0, 48(sp)
    li      a0, 99
    li      a1, 0
    addi    a2, sp, 48
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    bnez    a0, .Lfail
    ld      t0, 48(sp)
    bnez    t0, .Lfail

    li      t0, (1 << (SIGINT - 1)) | (1 << (SIGKILL - 1)) | (1 << (SIGSTOP - 1))
    sd      t0, 48(sp)
    li      a0, SIG_SETMASK
    addi    a1, sp, 48
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    bnez    a0, .Lfail

    li      a0, 0
    li      a1, 0
    addi    a2, sp, 48
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    bnez    a0, .Lfail
    ld      t0, 48(sp)
    li      t1, (1 << (SIGINT - 1))
    bne     t0, t1, .Lfail

    /* SIGINT 已阻塞时向自身发送不会终止；改为 SIG_IGN 后挂起位应被清除。 */
    mv      a0, s0
    li      a1, SIGINT
    li      a7, __NR_kill
    ecall
    bnez    a0, .Lfail

    li      t0, 1
    sd      t0, 0(sp)
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail

    li      t0, (1 << (SIGINT - 1))
    sd      t0, 48(sp)
    li      a0, SIG_UNBLOCK
    addi    a1, sp, 48
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    bnez    a0, .Lfail

    sd      zero, 0(sp)
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail

    /* kill 基本参数与默认忽略的 SIGCHLD 检查。 */
    mv      a0, s0
    li      a1, 0
    li      a7, __NR_kill
    ecall
    bnez    a0, .Lfail

    mv      a0, s0
    li      a1, -1
    li      a7, __NR_kill
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    mv      a0, s0
    li      a1, 65
    li      a7, __NR_kill
    ecall
    li      t0, -EINVAL
    bne     a0, t0, .Lfail

    li      a0, 0x7ffff
    li      a1, 0
    li      a7, __NR_kill
    ecall
    li      t0, -ESRCH
    bne     a0, t0, .Lfail

    li      a0, -0x7ffff
    li      a1, 0
    li      a7, __NR_kill
    ecall
    li      t0, -ESRCH
    bne     a0, t0, .Lfail

    mv      a0, s0
    li      a1, SIGCHLD
    li      a7, __NR_kill
    ecall
    bnez    a0, .Lfail

    /* c1：阻塞 SIGINT 后发给自身，调用 SIG_UNBLOCK 返回用户态前立即以 SIGINT 终止。 */
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_c1
    mv      s1, a0
    addi    t2, sp, 56
    wait4   s1, t2
    bne     a0, s1, .Lfail
    lw      t0, 56(sp)
    li      t1, SIGINT
    bne     t0, t1, .Lfail

    /* c2：尚未首次进入 U 模式前收到 SIGTERM，在 task_start 入口直接终止。 */
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_c2
    mv      s2, a0
    mv      a0, s2
    li      a1, SIGTERM
    li      a7, __NR_kill
    ecall
    bnez    a0, .Lfail
    addi    t2, sp, 56
    wait4   s2, t2
    bne     a0, s2, .Lfail
    lw      t0, 56(sp)
    li      t1, SIGTERM
    bne     t0, t1, .Lfail

    /* 进程组信号：同组内 SIG_IGN 的 c3 保持存活，阻塞于 wait4 的 c4 被唤醒并以 SIGINT 终止。 */
    addi    a0, sp, 48
    li      a1, 0
    li      a7, __NR_pipe2
    ecall
    bnez    a0, .Lfail
    lw      s5, 48(sp)          /* s5 = pipe 读端，s6 = pipe 写端。 */
    lw      s6, 52(sp)

    li      t0, 1
    sd      t0, 0(sp)
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail

    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_c3
    mv      s3, a0
    mv      a0, s3
    li      a1, 0
    li      a7, __NR_setpgid
    ecall
    bnez    a0, .Lfail

    sd      zero, 0(sp)
    li      a0, SIGINT
    mv      a1, sp
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigaction
    ecall
    bnez    a0, .Lfail

    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_c4
    mv      s4, a0
    mv      a0, s4
    mv      a1, s3
    li      a7, __NR_setpgid
    ecall
    bnez    a0, .Lfail

    mv      a0, s5
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail

    /* 借一次短命子进程让 FIFO 队列前的 c3、c4 及其孙进程全部进入阻塞态。 */
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_yield
    mv      s7, a0
    addi    t2, sp, 56
    wait4   s7, t2
    bne     a0, s7, .Lfail

    neg     a0, s3
    li      a1, SIGINT
    li      a7, __NR_kill
    ecall
    bnez    a0, .Lfail

    addi    t2, sp, 56
    wait4   s4, t2
    bne     a0, s4, .Lfail
    lw      t0, 56(sp)
    li      t1, SIGINT
    bne     t0, t1, .Lfail

    wait4   s3, t2, WNOHANG
    bnez    a0, .Lfail

    mv      a0, s6
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail

    addi    t2, sp, 56
    wait4   s3, t2
    bne     a0, s3, .Lfail
    lw      t0, 56(sp)
    li      t1, (33 << 8)
    bne     t0, t1, .Lfail
    j       .Ldone

.Lsig_c1:
    li      t0, (1 << (SIGINT - 1))
    sd      t0, 48(sp)
    li      a0, SIG_BLOCK
    addi    a1, sp, 48
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    bnez    a0, .Lfail
    li      a7, __NR_getpid
    ecall
    li      a1, SIGINT
    li      a7, __NR_kill
    ecall
    bnez    a0, .Lfail
    li      a0, SIG_UNBLOCK
    addi    a1, sp, 48
    li      a2, 0
    li      a3, 8
    li      a7, __NR_rt_sigprocmask
    ecall
    li      a0, 99
    j       .Lexit

.Lsig_c2:
    li      a0, 88
    j       .Lexit

.Lsig_c3:
    mv      a0, s6
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_pipe_waiter
    mv      s1, a0
    mv      a0, s5
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail
    addi    t2, sp, 56
    wait4   s1, t2
    bne     a0, s1, .Lfail
    li      a0, 33
    j       .Lexit

.Lsig_c4:
    mv      a0, s6
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail
    li      a0, SIGCHLD
    li      a1, 0
    li      a7, __NR_clone
    ecall
    bltz    a0, .Lfail
    beqz    a0, .Lsig_pipe_waiter
    mv      s1, a0
    mv      a0, s5
    li      a7, __NR_close
    ecall
    bnez    a0, .Lfail
    addi    t2, sp, 56
    wait4   s1, t2
    li      a0, 44
    j       .Lexit

.Lsig_pipe_waiter:
    mv      a0, s5
    mv      a1, sp
    li      a2, 1
    li      a7, __NR_read
    ecall
    li      a0, 0
    j       .Lexit

.Lsig_yield:
    li      a0, 0
    j       .Lexit

wait_probe_parent_orphans:
    probe_action WAIT_PROBE_SPAWN_EXITED
    blez    a0, .Lfail
    probe_action WAIT_PROBE_SPAWN
    blez    a0, .Lfail
    /* 父进程退出时同时有僵尸子进程和仍可运行的子进程。 */
.Ldone:
    probe_action WAIT_PROBE_PARENT_DONE
    li      a0, 0
    j       .Lexit
.Lfail:
    li      a0, 1
    j       .Lexit

wait_probe_child:
    probe_action WAIT_PROBE_CHILD_STARTED
    li      a0, WAIT_PROBE_EXIT_CODE
.Lexit:
    li      a7, __NR_exit
    ecall

wait_probe_fault:
    ebreak
    j       wait_probe_fault
.Lrelative_file: .asciz "tmp/fd-probe"
.Labsolute_file: .asciz "/tmp/fd-probe"
.Ltruncated: .asciz "/test/truncated"
.Lmissing: .asciz "/no-such-file"
.Lpipes: .asciz "/test/pipes"
.Ltime: .asciz "/test/time"
.Lrusage: .asciz "/test/rusage"
.Lpoll: .asciz "/test/poll"
.Lproc: .asciz "/test/proc"
.Ludp: .asciz "/test/udp"
.Licmp: .asciz "/test/icmp"
.Ludp_network: .asciz "/test/udp-network"
.Lcommands: .asciz "/test/commands"
.Lmmap: .asciz "/test/mmap"
.Ldirs: .asciz "/test/dirs"
.Ldirs_writable: .asciz "--writable-disk"
.Lsignals: .asciz "/test/signals"
.Llibc: .asciz "/test/libc"
.Ltools: .asciz "/test/tools"
.Lconsole: .asciz "/dev/console"
.Lempty_stdin: .asciz "/tmp/empty-stdin"
.Linit_path: .asciz "/init"
.Lchild_path: .asciz "/disk/bin/child"
.Ldisk_bin: .asciz "/disk/bin"
.Ldisk_up: .asciz "/disk/.."
.Lslash_dir: .asciz "/"
.Ltmp_dir: .asciz "/tmp"
.Ldot: .asciz "."
.Lempty_str: .asciz ""
.Lrel_name: .asciz "rel"
.Lrel_child: .asciz "./child"
.Larg_42: .asciz "42"
.Lenv_minux: .asciz "MINUX=1"
wait_probe_end:
