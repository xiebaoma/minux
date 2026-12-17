#include <stdio.h>
#include <unistd.h>

int main(void)
{
    char *argv[] = { "/bin/sh", NULL };
    char *envp[] = { "PATH=/bin", NULL };

    execve(argv[0], argv, envp);
    perror("init: /bin/sh");
    return 1;
}
