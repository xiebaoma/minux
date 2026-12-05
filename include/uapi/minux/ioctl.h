#ifndef MINUX_UAPI_IOCTL_H
#define MINUX_UAPI_IOCTL_H

#define TIOCGPGRP  0x540f
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413

#ifndef __ASSEMBLER__
struct winsize {
	unsigned short ws_row;
	unsigned short ws_col;
	unsigned short ws_xpixel;
	unsigned short ws_ypixel;
};
#endif

#endif
