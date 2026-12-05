    .text
    .globl _start
    .type _start, @function
_start:
    /* exec 已将 sp 对齐到 16 字节。栈上依次是 argc、argv[]、NULL、envp[]。 */
    ld      a0, 0(sp)
    addi    a1, sp, 8
    slli    t0, a0, 3
    add     a2, a1, t0
    addi    a2, a2, 8
    la      t1, environ
    sd      a2, 0(t1)
    call    main
    tail    exit                /* a0 已是 main 的返回值，经 exit 刷新缓冲流。 */
    .size _start, . - _start
