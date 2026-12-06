#ifndef MINUX_UAPI_IOCTL_H
#define MINUX_UAPI_IOCTL_H

#define TIOCGPGRP  0x540f
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCGMODE  0x5450
#define TIOCSMODE  0x5451
#define TIOCPHIST  0x5452
#define TIOCCWAIT  0x5453
#define TIOCCAPPLY 0x5454

#define MINUX_TTY_CANONICAL 0U
#define MINUX_TTY_RAW       1U

#define MINUX_TTY_EVENT_LINE 0U
#define MINUX_TTY_EVENT_TAB  1U

#define MINUX_TTY_WAIT_REGISTER 1U

#define MINUX_TTY_REDRAW_INPLACE  0U
#define MINUX_TTY_REDRAW_REANCHOR 1U

#ifndef __ASSEMBLER__
struct minux_history_entry {
	unsigned int len;
	const char *data;
};

struct minux_tty_completion {
	unsigned int flags;
	unsigned int event;
	unsigned int len;
	unsigned int cursor;
	unsigned int cap;
	char *data;
};

struct minux_tty_edit {
	unsigned int len;
	unsigned int cursor;
	unsigned int flags;
	const char *data;
};

struct winsize {
	unsigned short ws_row;
	unsigned short ws_col;
	unsigned short ws_xpixel;
	unsigned short ws_ypixel;
};
#endif

#endif
