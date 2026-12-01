#include <string.h>
#include <unistd.h>

int main(int argc, char **argv, char **envp)
{
	if (argc != 2 || !envp[0] || strcmp(envp[0], "MINUX=1"))
		return 1;
	if (write_all(STDOUT_FILENO, argv[1], strlen(argv[1])) < 0)
		return 2;
	return 37;
}
