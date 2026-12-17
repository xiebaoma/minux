#include <stdint.h>
#include <string.h>
#include <unistd.h>

static volatile uint64_t data_magic = UINT64_C(0x1122334455667788);
static volatile unsigned char bss_pages[4200];

static int __attribute__((noinline)) check_stack_alignment(void)
{
    _Alignas(16) unsigned char aligned[32];

    aligned[0] = 1;
    return ((uintptr_t)aligned & 15U) == 0 && aligned[0] == 1;
}

int main(int argc, char **argv, char **envp)
{
    static const char greeting[] = "Minux x86-64: /init (C) stdout via /dev/console\n";

    if (!check_stack_alignment())
        return 1;
    if (argc != 1 || !argv[0] || strcmp(argv[0], "/init") != 0 || argv[1] != NULL)
        return 2;
    if (envp != environ || !envp || envp[0] != NULL)
        return 3;
    if (data_magic != UINT64_C(0x1122334455667788) || bss_pages[0] != 0 || bss_pages[4096] != 0)
        return 4;
    data_magic++;
    bss_pages[4096] = 0x5a;
    if (data_magic != UINT64_C(0x1122334455667789) || bss_pages[4096] != 0x5a)
        return 5;
    if (write_all(STDOUT_FILENO, greeting, sizeof(greeting) - 1) < 0)
        return 6;
    return 0;
}
