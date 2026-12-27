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
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    uintptr_t tail_base = (uintptr_t)tail_pages;
    uintptr_t tail_end = tail_base + sizeof(tail_pages);

    if (argc < 2 || !argv[1])
        return 90;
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
