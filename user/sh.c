#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include "sh_complete.h"
#include "sh_parse.h"

#define TTY_EDIT_MAX 511

static int has_tty;
static pid_t sh_pgid;

static int say(const char *text)
{
	return write_all(STDERR_FILENO, text, strlen(text));
}

static void record_history(const char *line)
{
	const char *text = line;
	struct minux_history_entry entry;

	while (*text == ' ' || *text == '\t')
		text++;
	if (!*text)
		return;
	entry.len = strlen(line);
	entry.data = line;
	ioctl(STDIN_FILENO, TIOCPHIST, &entry);
}

static void register_completion(void)
{
	struct minux_tty_completion req = {
		.flags = MINUX_TTY_WAIT_REGISTER,
	};

	ioctl(STDIN_FILENO, TIOCCWAIT, &req);
}

static void handle_tab_completion(const char *line, size_t len, size_t cursor)
{
	struct sh_completion comp = { 0 };
	struct minux_tty_edit edit;

	if (complete_line(line, len, cursor, TTY_EDIT_MAX, &comp) < 0) {
		edit.len = (unsigned int)len;
		edit.cursor = (unsigned int)cursor;
		edit.flags = MINUX_TTY_REDRAW_INPLACE;
		edit.data = line;
		ioctl(STDIN_FILENO, TIOCCAPPLY, &edit);
		return;
	}
	edit.len = (unsigned int)comp.len;
	edit.cursor = (unsigned int)comp.cursor;
	edit.data = comp.line;
	if (comp.count > 1) {
		print_completion_matches(STDERR_FILENO, &comp);
		say("minux$ ");
		edit.flags = MINUX_TTY_REDRAW_REANCHOR;
	} else {
		edit.flags = MINUX_TTY_REDRAW_INPLACE;
	}
	ioctl(STDIN_FILENO, TIOCCAPPLY, &edit);
	free_completion(&comp);
}

static void wait_tty_line(void)
{
	char edit_buf[TTY_EDIT_MAX + 1];

	for (;;) {
		struct minux_tty_completion req = {
			.cap = TTY_EDIT_MAX,
			.data = edit_buf,
		};
		if (ioctl(STDIN_FILENO, TIOCCWAIT, &req) < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (req.event == MINUX_TTY_EVENT_LINE)
			return;
		edit_buf[req.len] = '\0';
		handle_tab_completion(edit_buf, req.len, req.cursor);
	}
}

/* 只读到本行结尾，下一行可能属于前台子进程。 */
static int read_command(char **out)
{
	size_t cap = 128, used = 0;
	const char *error = NULL;
	char *line = malloc(cap);

	*out = NULL;
	if (!line)
		error = "sh: out of memory\n";
	if (has_tty)
		wait_tty_line();
	for (;;) {
		char buf[128];
		ssize_t n = read(STDIN_FILENO, buf, has_tty ? sizeof(buf) : 1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(line);
			return -1;
		}
		if (!n) {
			if (!used && !error) {
				free(line);
				return 0;
			}
			break;
		}
		int done_line = 0;
		for (ssize_t i = 0; i < n; i++) {
			char ch = buf[i];
			if (ch == '\n') {
				done_line = 1;
				break;
			}
			if (error)
				continue;
			if (!ch) {
				error = "sh: NUL in command line\n";
				continue;
			}
			if (used + 1 >= cap) {
				if (cap > (size_t)-1 / 2) {
					error = "sh: out of memory\n";
					continue;
				}
				size_t next_cap = cap * 2;
				char *grown = realloc(line, next_cap);
				if (!grown) {
					error = "sh: out of memory\n";
					continue;
				}
				line = grown;
				cap = next_cap;
			}
			line[used++] = ch;
		}
		if (done_line)
			break;
	}
	if (error) {
		say(error);
		free(line);
		return 2;
	}
	line[used] = '\0';
	*out = line;
	return 1;
}

static const char *cd_reason(int err)
{
	switch (err) {
	case ENOENT:
		return "No such file or directory";
	case ENOTDIR:
		return "Not a directory";
	case ENAMETOOLONG:
		return "File name too long";
	case EACCES:
		return "Permission denied";
	default:
		return "cannot change directory";
	}
}

static int apply_redirects(const struct command *cmd, int keep_fds)
{
	for (size_t i = 0; i < cmd->nredirects; i++) {
		const struct redirect *r = &cmd->redirects[i];
		int flags = r->target == STDIN_FILENO
			? O_RDONLY
			: O_WRONLY | O_CREAT | (r->append ? O_APPEND : O_TRUNC);
		int fd = open(r->path, flags, 0666);

		if (fd < 0) {
			say("sh: cannot open ");
			say(r->path);
			say("\n");
			return -1;
		}
		if (keep_fds) {
			if (fd != r->target) {
				if (dup3(fd, r->target, 0) < 0) {
					say("sh: cannot duplicate fd\n");
					close(fd);
					return -1;
				}
				close(fd);
			}
		} else {
			close(fd);
		}
	}
	return 0;
}

static int run_cd(const struct command *cmd, int keep_fds)
{
	const char *dir;

	if (apply_redirects(cmd, keep_fds) < 0)
		return 1;
	if (cmd->argc > 2) {
		say("sh: cd: too many arguments\n");
		return 1;
	}
	dir = cmd->argc == 2 ? cmd->argv[1] : "/";
	if (chdir(dir) < 0) {
		int err = errno;

		say("sh: cd: ");
		say(dir);
		say(": ");
		say(cd_reason(err));
		say("\n");
		return 1;
	}
	return 0;
}

/* fd 可能恰好就是目标编号，例如打开文件时标准输出已经关闭。 */
static void move_fd(int fd, int target)
{
	if (fd == target)
		return;
	if (dup3(fd, target, 0) < 0) {
		say("sh: cannot duplicate fd\n");
		_exit(1);
	}
	close(fd);
}

static _Noreturn void exec_command(const struct command *cmd)
{
	if (!strcmp(cmd->argv[0], "cd"))
		_exit(run_cd(cmd, 1));
	if (apply_redirects(cmd, 1) < 0)
		_exit(1);
	execvp(cmd->argv[0], cmd->argv);
	if (errno == E2BIG) {
		say("sh: argument list too long\n");
		_exit(126);
	}
	say("sh: cannot execute ");
	say(cmd->argv[0]);
	say("\n");
	_exit(127);
}

/* 子进程只能在父进程建完整组并交出 TTY 后开始使用标准流。 */
static void await_foreground(int gate[2], const sigset_t *int_mask)
{
	char unused;
	ssize_t n;

	close(gate[1]);
	do {
		n = read(gate[0], &unused, 1);
	} while (n < 0 && errno == EINTR);
	close(gate[0]);
	if (n != 0 || sigprocmask(SIG_UNBLOCK, int_mask, NULL) < 0)
		_exit(1);
}

static int give_foreground(pid_t pgid)
{
	sigset_t pending;

	if (tcsetpgrp(STDIN_FILENO, pgid) < 0) {
		say("sh: tcsetpgrp failed\n");
		return -1;
	}
	/* 交接后新按键直达作业；交接前的 Ctrl-C 仍挂在 shell 上。 */
	if (sigpending(&pending) < 0 ||
	    (sigismember(&pending, SIGINT) && kill(-pgid, SIGINT) < 0)) {
		say("sh: signal failed\n");
		return -1;
	}
	return 0;
}

static int run_pipeline(const struct pipeline *pipeline)
{
	int result = 1;
	pid_t *children = malloc(pipeline->count * sizeof(*children));
	if (!children) {
		say("sh: out of memory\n");
		return 1;
	}

	int gate[2];
	sigset_t int_mask, old_mask;
	if (has_tty) {
		sigemptyset(&int_mask);
		sigaddset(&int_mask, SIGINT);
		if (sigprocmask(SIG_BLOCK, &int_mask, &old_mask) < 0) {
			say("sh: signal failed\n");
			goto out;
		}
		if (signal(SIGINT, SIG_DFL) == SIG_ERR) {
			sigprocmask(SIG_SETMASK, &old_mask, NULL);
			say("sh: signal failed\n");
			goto out;
		}
		if (pipe(gate) < 0) {
			say("sh: pipe failed\n");
			signal(SIGINT, SIG_IGN);
			sigprocmask(SIG_SETMASK, &old_mask, NULL);
			goto out;
		}
	}

	pid_t last_pid = -1;
	int prev_read = -1;
	size_t started = 0;
	for (size_t i = 0; i < pipeline->count; i++) {
		int next_pipe[2] = { -1, -1 };
		if (i + 1 < pipeline->count && pipe(next_pipe) < 0) {
			say("sh: pipe failed\n");
			break;
		}
		pid_t pid = fork();
		if (!pid) {
			if (has_tty)
				await_foreground(gate, &int_mask);
			if (next_pipe[0] >= 0)
				close(next_pipe[0]);
			if (prev_read >= 0)
				move_fd(prev_read, STDIN_FILENO);
			if (next_pipe[1] >= 0)
				move_fd(next_pipe[1], STDOUT_FILENO);
			exec_command(&pipeline->commands[i]);
		}
		/* 两次 fork 之间只保留下一段需要的数据管道读端。 */
		if (prev_read >= 0)
			close(prev_read);
		if (next_pipe[1] >= 0)
			close(next_pipe[1]);
		prev_read = next_pipe[0];
		if (pid < 0) {
			say("sh: fork failed\n");
			break;
		}
		children[started++] = pid;
		if (has_tty && setpgid(pid, children[0]) < 0) {
			say("sh: setpgid failed\n");
			break;
		}
		if (i + 1 == pipeline->count)
			last_pid = pid;
	}

	if (prev_read >= 0)
		close(prev_read);
	int ready = last_pid > 0 && (!has_tty || give_foreground(children[0]) == 0);
	if (!ready) {
		for (size_t i = 0; i < started; i++)
			kill(children[i], SIGKILL);
	}
	if (has_tty) {
		signal(SIGINT, SIG_IGN);
		sigprocmask(SIG_SETMASK, &old_mask, NULL);
		close(gate[0]);
		close(gate[1]);
	}
	for (size_t i = 0; i < started; i++) {
		int status;
		pid_t done;
		do {
			done = waitpid(children[i], &status, 0);
		} while (done < 0 && errno == EINTR);
		if (done < 0) {
			say("sh: wait failed\n");
			ready = 0;
		} else if (ready && done == last_pid) {
			result = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
		}
	}
	if (has_tty && tcsetpgrp(STDIN_FILENO, sh_pgid) < 0) {
		say("sh: tcsetpgrp failed\n");
		result = 1;
	}
out:
	free(children);
	return result;
}

static int run_line(char *line, int last_status)
{
	struct pipeline pipeline = { 0 };
	const char *error = parse_line(line, &pipeline);
	if (error)
		say(error);
	else if (pipeline.count == 1 && !strcmp(pipeline.commands[0].argv[0], "cd"))
		last_status = run_cd(&pipeline.commands[0], 0);
	else if (pipeline.count)
		last_status = run_pipeline(&pipeline);
	free_pipeline(&pipeline);
	return last_status;
}

int main(void)
{
	int last_status = 0;

	has_tty = isatty(STDIN_FILENO);
	if (has_tty) {
		sh_pgid = getpid();
		if (getpgrp() != sh_pgid && setpgid(0, sh_pgid) == 0)
			tcsetpgrp(STDIN_FILENO, sh_pgid);
		else
			sh_pgid = getpgrp();
		if (signal(SIGINT, SIG_IGN) == SIG_ERR) {
			say("sh: signal failed\n");
			return 1;
		}
	}

	for (;;) {
		char *line = NULL;

		if (has_tty)
			register_completion();
		if (say("minux$ ") < 0)
			return 1;
		int result = read_command(&line);
		if (!result)
			return has_tty ? 0 : last_status;
		if (result < 0) {
			say("sh: read failed\n");
			return 1;
		}
		if (result == 1) {
			if (has_tty)
				record_history(line);
			last_status = run_line(line, last_status);
			free(line);
		}
	}
}
