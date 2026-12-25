#ifndef MINUX_UAPI_IOCTL_H
#define MINUX_UAPI_IOCTL_H

#define TIOCGPGRP  0x540f
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCGMODE  0x5450
#define TIOCSMODE  0x5451

#define MINUX_TTY_CANONICAL   0U
#define MINUX_TTY_RAW         1U /* No echo, Ctrl-C still sends SIGINT. */
#define MINUX_TTY_RAW_NOISIG  2U /* Deliver every byte, including Ctrl-C. */

#ifndef __ASSEMBLER__
struct winsize {
	unsigned short ws_row;
	unsigned short ws_col;
	unsigned short ws_xpixel;
	unsigned short ws_ypixel;
};
#endif

#endif
