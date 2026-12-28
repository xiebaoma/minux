#include <asm/unistd.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "syscall_internal.h"

#define PAGE_BYTES 4096UL
#define LARGE_PAGE_BYTES (UINT64_C(1) << 21)
#define UNMAPPED_LOW PAGE_BYTES
#define PML4_SPAN (UINT64_C(1) << 39)
#define KERNEL_DIRECT UINT64_C(0xffff800000000000)

static const char expected_input[] = "minux v4.5 initramfs read ok\n";
static uint64_t data_marker = UINT64_C(0x2468ace013579bdf);
/* Placed at the end of .bss so tail_pages + sizeof(tail_pages) hits the unmapped gap. */
static unsigned char tail_pages[2 * PAGE_BYTES]
    __attribute__((section(".tail_bss"), aligned(PAGE_BYTES)));

static int __attribute__((noinline)) check_inner_alignment(void)
{
    _Alignas(16) unsigned char inner[16];

    inner[0] = 0x3c;
    return ((uintptr_t)inner & 15U) == 0 && inner[0] == 0x3c;
}

static int __attribute__((noinline)) check_nested_alignment(void)
{
    _Alignas(16) unsigned char outer[24];

    outer[0] = 0xa5;
    return ((uintptr_t)outer & 15U) == 0 && outer[0] == 0xa5 && check_inner_alignment();
}

static int expect_read_err(int fd, void *buf, size_t len, int expected_errno)
{
    errno = 0;
    return read(fd, buf, len) == -1 && errno == expected_errno;
}

static int expect_write_err(int fd, const void *buf, size_t len, int expected_errno)
{
    errno = 0;
    return write(fd, buf, len) == -1 && errno == expected_errno;
}

static int run_ok_probe(int argc, char **argv, char **envp, uintptr_t tail_base, uintptr_t tail_end)
{
    const size_t expected_len = sizeof(expected_input) - 1;
    const size_t short_len = 5;

    if (!check_nested_alignment())
        return 1;
    if (argc != 3 || !argv[0] || !argv[1] || !argv[2] || argv[3] != NULL ||
        strcmp(argv[0], "/test/c-probe") != 0 || strcmp(argv[1], "ok") != 0 ||
        strcmp(argv[2], "arg2") != 0)
        return 2;
    if (envp != environ || !envp || !envp[0] || !envp[1] || envp[2] != NULL ||
        strcmp(envp[0], "MINUX=v4.5") != 0 || strcmp(envp[1], "ARCH=x86_64") != 0)
        return 3;
    const char *env_minux = getenv("MINUX");
    const char *env_arch = getenv("ARCH");

    if (!env_minux || strcmp(env_minux, "v4.5") != 0 ||
        !env_arch || strcmp(env_arch, "x86_64") != 0 || getenv("MISSING") != NULL)
        return 4;
    if (data_marker != UINT64_C(0x2468ace013579bdf) ||
        tail_pages[0] != 0 || tail_pages[PAGE_BYTES] != 0 ||
        (tail_base & (PAGE_BYTES - 1)) != 0)
        return 5;
    data_marker ^= UINT64_C(0xff);

    /* An invalid descriptor must propagate -EBADF into errno. */
    errno = 0;
    if (close(9) != -1 || errno != EBADF)
        return 6;

    /* Invalid fd and wrong access mode checks. */
    if (!expect_read_err(STDOUT_FILENO, tail_pages, 1, EBADF) ||
        !expect_write_err(STDIN_FILENO, expected_input, 1, EBADF) ||
        !expect_read_err(9, tail_pages, 1, EBADF) ||
        !expect_write_err(9, expected_input, 1, EBADF))
        return 7;

    /* Zero-length read/write succeed with 0 without modifying errno. */
    errno = 0;
    if (read(STDIN_FILENO, tail_pages, 0) != 0 || write(STDOUT_FILENO, expected_input, 0) != 0 ||
        errno != 0)
        return 8;

    /* Bad pointers (NULL, .rodata, unmapped user pages, kernel address, wraparound) return EFAULT. */
    if (!expect_read_err(STDIN_FILENO, NULL, 1, EFAULT) ||
        !expect_read_err(STDIN_FILENO, (void *)(uintptr_t)expected_input, 1, EFAULT) ||
        !expect_read_err(STDIN_FILENO, (void *)tail_end, 4, EFAULT) ||
        !expect_read_err(STDIN_FILENO, (void *)UNMAPPED_LOW, 4, EFAULT) ||
        !expect_read_err(STDIN_FILENO, (void *)KERNEL_DIRECT, 4, EFAULT) ||
        !expect_read_err(STDIN_FILENO, (void *)UINTPTR_MAX, 2, EFAULT))
        return 9;
    if (!expect_write_err(STDOUT_FILENO, NULL, 1, EFAULT) ||
        !expect_write_err(STDOUT_FILENO, (void *)tail_end, 4, EFAULT) ||
        !expect_write_err(STDOUT_FILENO, (void *)UNMAPPED_LOW, 4, EFAULT) ||
        !expect_write_err(STDOUT_FILENO, (void *)KERNEL_DIRECT, 4, EFAULT) ||
        !expect_write_err(STDOUT_FILENO, (void *)UINTPTR_MAX, 2, EFAULT))
        return 10;

    /* Cross-page short read: only 5 writable bytes exist before the unmapped gap at tail_end. */
    unsigned char *short_dst = (unsigned char *)(tail_end - short_len);
    char assembled[64];

    errno = 0;
    if (read(STDIN_FILENO, short_dst, 12) != (ssize_t)short_len || errno != 0 ||
        memcmp(short_dst, expected_input, short_len) != 0)
        return 11;
    memcpy(assembled, short_dst, short_len);
    /* A subsequent EFAULT read must not advance file->pos past byte 5. */
    if (!expect_read_err(STDIN_FILENO, (void *)tail_end, 4, EFAULT))
        return 12;

    /* Valid cross-page read straddling tail_pages[PAGE_BYTES] to EOF. */
    unsigned char *cross_dst = (unsigned char *)(tail_base + PAGE_BYTES - 6);
    size_t got = 0;

    for (;;) {
        ssize_t n = read(STDIN_FILENO, cross_dst + got, 7);

        if (n < 0)
            return 13;
        if (n == 0)
            break;
        got += (size_t)n;
        if (got > sizeof(assembled) - short_len)
            return 14;
    }
    if (got != expected_len - short_len ||
        memcmp(cross_dst, expected_input + short_len, got) != 0)
        return 15;
    memcpy(assembled + short_len, cross_dst, got);

    /* Cross-page short write: 4 readable bytes right before the unmapped gap at tail_end. */
    static const char short_tag[] = "OK!\n";
    unsigned char *short_src = (unsigned char *)(tail_end - (sizeof(short_tag) - 1));

    memcpy(short_src, short_tag, sizeof(short_tag) - 1);
    errno = 0;
    if (write(STDOUT_FILENO, short_src, 16) != (ssize_t)(sizeof(short_tag) - 1) || errno != 0)
        return 16;

    /* Valid cross-page write straddling tail_pages[PAGE_BYTES] to /dev/console. */
    static const char prefix[] = "Minux x86-64: C probe ok: ";
    const size_t prefix_len = sizeof(prefix) - 1;
    unsigned char *cross_src = (unsigned char *)(tail_base + PAGE_BYTES - 10);

    memcpy(cross_src, prefix, prefix_len);
    memcpy(cross_src + prefix_len, assembled, expected_len);
    if (write_all(STDOUT_FILENO, cross_src, prefix_len + expected_len) < 0)
        return 17;
    return 42;
}

static long fork_wait_direct_exit(void)
{
    long waited;

    /*
     * Keep the parent off its user stack until wait4 reaps the child so every
     * PT in the address space remains shared across both fork and exit.
     */
    __asm__ volatile(
        "movl %1, %%eax\n\t"
        "syscall\n\t"
        "testq %%rax, %%rax\n\t"
        "jg 1f\n\t"
        "jl 2f\n\t"
        "xorl %%edi, %%edi\n\t"
        "movl %2, %%eax\n\t"
        "syscall\n\t"
        "ud2\n"
        "1:\n\t"
        "movq %%rax, %%rdi\n\t"
        "xorl %%esi, %%esi\n\t"
        "xorl %%edx, %%edx\n\t"
        "xorl %%r10d, %%r10d\n\t"
        "movl %3, %%eax\n\t"
        "syscall\n"
        "2:"
        : "=a"(waited)
        : "i"(__NR_fork), "i"(__NR_exit), "i"(__NR_wait4)
        : "rcx", "r11", "rdi", "rsi", "rdx", "r10", "memory");
    return waited;
}

static int check_shared_pt_reclaim(void)
{
    const size_t span = 2 * LARGE_PAGE_BYTES;
    void *hint = (void *)(uintptr_t)(2 * LARGE_PAGE_BYTES);
    uint64_t *region = mmap(hint, span, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct rusage before, after, ru;
    int status;

    if (region != hint)
        return 20;
    for (size_t i = 0; i < span / PAGE_BYTES; i++)
        region[i * (PAGE_BYTES / sizeof(*region))] = UINT64_C(0x540000) + i;

    /* 1. Every PT stays shared with the parent: zero leaf visits and zero frame ref ops. */
    memset(&before, 0, sizeof(before));
    memset(&after, 0, sizeof(after));
    if (getrusage(RUSAGE_CHILDREN, &before) != 0)
        return 21;
    if (fork_wait_direct_exit() <= 0)
        return 22;
    if (getrusage(RUSAGE_CHILDREN, &after) != 0)
        return 22;
    unsigned long dup_tables = after.ru_mm_dup.tables - before.ru_mm_dup.tables;
    unsigned long destroy_tables = after.ru_mm_destroy.tables - before.ru_mm_destroy.tables;
    if (after.ru_mm_dup.leaf_slots != before.ru_mm_dup.leaf_slots ||
        after.ru_mm_dup.present_visits != before.ru_mm_dup.present_visits ||
        after.ru_mm_dup.refs != before.ru_mm_dup.refs ||
        after.ru_mm_dup.writable != before.ru_mm_dup.writable ||
        dup_tables < 3 ||
        after.ru_mm_destroy.leaf_slots != before.ru_mm_destroy.leaf_slots ||
        after.ru_mm_destroy.present_visits != before.ru_mm_destroy.present_visits ||
        after.ru_mm_destroy.refs != before.ru_mm_destroy.refs ||
        after.ru_mm_destroy.writable != before.ru_mm_destroy.writable ||
        destroy_tables != dup_tables)
        return 23;

    /* 2. Normal C fork + _exit: only the single stack PT is split; the 1024
     * pages in both shared region PTs and the ELF PT incur zero visits or refs. */
    pid_t pid = fork();
    if (pid < 0)
        return 24;
    if (!pid)
        _exit(19);
    memset(&ru, 0, sizeof(ru));
    if (wait4(pid, &status, 0, &ru) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 19 ||
        ru.ru_mm_dup.leaf_slots || ru.ru_mm_dup.present_visits || ru.ru_mm_dup.refs ||
        ru.ru_mm_destroy.leaf_slots != 1024 ||
        ru.ru_mm_destroy.present_visits != ru.ru_mm_destroy.refs ||
        ru.ru_mm_destroy.refs == 0 || ru.ru_mm_destroy.refs >= 16 ||
        ru.ru_mm_destroy.tables != ru.ru_mm_dup.tables + 1)
        return 24;

    /* 3. Immediate execve destroys the cloned shared-PT mm while parent holds PTs. */
    pid = fork();
    if (pid < 0)
        return 24;
    if (!pid) {
        char *exec_argv[3], *exec_envp[1];

        exec_argv[0] = "/test/c-probe";
        exec_argv[1] = "noop";
        exec_argv[2] = NULL;
        exec_envp[0] = NULL;
        execve(exec_argv[0], exec_argv, exec_envp);
        _exit(127);
    }
    memset(&ru, 0, sizeof(ru));
    if (wait4((pid_t)pid, &status, 0, &ru) != (pid_t)pid ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        ru.ru_mm_dup.leaf_slots || ru.ru_mm_dup.present_visits || ru.ru_mm_dup.refs)
        return 25;

    /* 3. Parent exits before child across three generations; last survivor reclaims PTs. */
    int gate[2], done[2];
    if (pipe(gate) != 0 || pipe(done) != 0)
        return 26;
    pid_t gen1 = fork();
    if (gen1 < 0)
        return 27;
    if (!gen1) {
        uint64_t *lineage = mmap(NULL, span, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (lineage == MAP_FAILED)
            _exit(28);
        for (size_t i = 0; i < span / PAGE_BYTES; i += 64)
            lineage[i * (PAGE_BYTES / sizeof(*lineage))] = UINT64_C(0x990000) + i;

        pid_t gen2 = fork();
        if (gen2 < 0)
            _exit(29);
        if (gen2 > 0)
            _exit(41); /* gen1 exits while gen2 still holds both shared PTs. */

        char token = 0;
        close(gate[1]);
        if (read(gate[0], &token, 1) != 1 || token != 'G')
            _exit(30);
        close(gate[0]);

        int p23[2];
        if (pipe(p23) != 0)
            _exit(31);
        pid_t gen3 = fork();
        if (gen3 < 0)
            _exit(32);
        if (gen3 > 0)
            _exit(0); /* gen2 also exits before gen3. */

        close(p23[1]);
        if (read(p23[0], &token, 1) != 0)
            _exit(33);
        close(p23[0]);

        for (size_t i = 0; i < span / PAGE_BYTES; i += 64) {
            if (lineage[i * (PAGE_BYTES / sizeof(*lineage))] != UINT64_C(0x990000) + i)
                _exit(34);
        }
        lineage[0] = UINT64_C(0xdeadbeef);
        if (lineage[0] != UINT64_C(0xdeadbeef) ||
            lineage[(LARGE_PAGE_BYTES / sizeof(*lineage))] != UINT64_C(0x990000) + 512)
            _exit(35);
        token = 'K';
        if (write(done[1], &token, 1) != 1)
            _exit(36);
        _exit(0);
    }

    close(gate[0]);
    close(done[1]);
    if (waitpid(gen1, &status, 0) != gen1 || !WIFEXITED(status) || WEXITSTATUS(status) != 41)
        return 37;
    if (write(gate[1], "G", 1) != 1 || close(gate[1]) != 0)
        return 38;
    char reply = 0, eof = 0;
    if (read(done[0], &reply, 1) != 1 || reply != 'K' ||
        read(done[0], &eof, 1) != 0 || close(done[0]) != 0)
        return 39;

    for (size_t i = 0; i < span / PAGE_BYTES; i += 32) {
        if (region[i * (PAGE_BYTES / sizeof(*region))] != UINT64_C(0x540000) + i)
            return 40;
    }
    if (munmap(region, span) != 0)
        return 41;
    return 0;
}

static int run_shell_abi_probe(void)
{
    struct {
        struct stat st;
        uint64_t canary;
    } file = { .canary = UINT64_C(0x123456789abcdef0) };
    struct stat named;
    struct {
        struct sigaction act;
        uint64_t canary;
    } action = { .canary = UINT64_C(0x123456789abcdef0) };

    if (fstat(STDIN_FILENO, &file.st) != 0 || !S_ISREG(file.st.st_mode) ||
        file.st.st_nlink != 1 || file.st.st_blksize != PAGE_BYTES ||
        file.st.st_size != sizeof(expected_input) - 1 ||
        file.canary != UINT64_C(0x123456789abcdef0))
        return 1;
    if (stat("/test/input.txt", &named) != 0 || named.st_ino != file.st.st_ino ||
        named.st_dev != file.st.st_dev || !S_ISREG(named.st_mode))
        return 2;
    if (sigaction(SIGINT, NULL, &action.act) != 0 || action.act.sa_handler != SIG_DFL ||
        action.act.sa_flags || action.act.sa_restorer || action.act.sa_mask ||
        action.canary != UINT64_C(0x123456789abcdef0))
        return 3;
    if (signal(SIGINT, SIG_IGN) != SIG_DFL || signal(SIGINT, SIG_DFL) != SIG_IGN)
        return 4;

    if (mmap(NULL, PAGE_BYTES, PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED ||
        errno != EINVAL)
        return 9;

    /* Linux LP64 调用者只为 rusage 预留 144 字节，后面的区域必须保持原值。 */
    unsigned char legacy[sizeof(struct rusage)];
    memset(legacy, 0xa5, sizeof(legacy));
    if (__syscall2(__NR_getrusage, RUSAGE_SELF, (long)legacy) != 0 ||
        legacy[LINUX_RUSAGE_SIZE - 1] != 0 || legacy[LINUX_RUSAGE_SIZE] != 0xa5)
        return 11;

    /* Place shared pages on both sides of the first PML4 boundary. */
    const size_t length = 3 * PAGE_BYTES;
    char *hint = (void *)(uintptr_t)(PML4_SPAN - PAGE_BYTES);
    char *shared = mmap(hint, length, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int fds[2], status;

    if (shared != hint || pipe(fds) != 0)
        return 5;
    char *cross = shared + PAGE_BYTES - 1;
    volatile char *parent_page = shared + 2 * PAGE_BYTES;

    cross[0] = 'A';
    cross[1] = 'a';
    *parent_page = 'C';
    long child = __syscall0(__NR_fork);

    if (child < 0)
        return 6;
    if (!child) {
        /* A kernel read must resolve COW in both root slots. */
        if (close(fds[1]) || read(fds[0], cross, 2) != 2 ||
            cross[0] != 'B' || cross[1] != 'b' || *parent_page != 'C')
            _exit(7);
        _exit(37);
    }
    /* Resolve COW in the parent's later slot before waking the child. */
    *parent_page = 'D';
    if (close(fds[0]) || write(fds[1], "Bb", 2) != 2 || close(fds[1]) ||
        __syscall4(__NR_wait4, child, (long)&status, 0, (long)legacy) != child ||
        legacy[LINUX_RUSAGE_SIZE] != 0xa5 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 37 || cross[0] != 'A' || cross[1] != 'a' ||
        *parent_page != 'D' || munmap(shared, length))
        return 8;

    char *replacement = mmap(hint, length, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (replacement != hint || replacement[PAGE_BYTES - 1] || replacement[PAGE_BYTES] ||
        replacement[2 * PAGE_BYTES] || munmap(replacement, length))
        return 10;
    return check_shared_pt_reclaim();
}

int main(int argc, char **argv, char **envp)
{
    uintptr_t tail_base = (uintptr_t)tail_pages;
    uintptr_t tail_end = tail_base + sizeof(tail_pages);

    if (argc < 2 || !argv[1])
        return 90;
    if (strcmp(argv[1], "noop") == 0)
        return 0;
    if (strcmp(argv[1], "ok") == 0)
        return run_ok_probe(argc, argv, envp, tail_base, tail_end);
    if (strcmp(argv[1], "shell-abi") == 0)
        return run_shell_abi_probe();
    if (strcmp(argv[1], "fault-unmapped") == 0) {
        volatile unsigned char byte = *(const volatile unsigned char *)tail_end;

        (void)byte;
        return 91;
    }
    if (strcmp(argv[1], "fault-ro") == 0) {
        *(volatile char *)(uintptr_t)expected_input = 'X';
        return 92;
    }
    if (strcmp(argv[1], "fault-nx") == 0) {
        tail_pages[0] = 0xc3; /* retq */
        ((void (*)(void))tail_base)();
        return 93;
    }
    if (strcmp(argv[1], "fault-fp") == 0) {
        __asm__ volatile("fnop");
        return 94;
    }
    if (strcmp(argv[1], "fault-sse") == 0) {
        /* pxor %xmm0, %xmm0 encoded directly so -mgeneral-regs-only accepts it. */
        __asm__ volatile(".byte 0x66, 0x0f, 0xef, 0xc0");
        return 95;
    }
    return 96;
}
