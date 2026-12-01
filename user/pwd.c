#include <string.h>
#include <unistd.h>

int main(void)
{
	char cwd[256];

	if (!getcwd(cwd, sizeof(cwd))) {
		write_all(STDERR_FILENO, "pwd: cannot get current directory\n", 34);
		return 1;
	}
	if (write_all(STDOUT_FILENO, cwd, strlen(cwd)) ||
	    write_all(STDOUT_FILENO, "\n", 1))
		return 1;
	return 0;
}
