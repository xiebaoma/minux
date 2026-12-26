# Minux

English | [简体中文](README.zh-CN.md)

<img src="docs/images/minux-logo.svg" alt="Minux logo" width="360">

Minux is a small Unix-like operating system with a monolithic kernel. It began as a hands-on project to study operating system internals. As Minux grew from a bootable kernel into a system with its own user space, automated regression tests, subsystem design notes, and release checks became part of its development.

The RISC-V port runs in QEMU with an interactive shell, its own libc, persistent ext2 storage, and IPv4 networking with UDP and ICMP Echo. The x86-64 port boots via UEFI to a COM1 shell with an embedded initramfs. On the G31XC-N100, Minux uses an Intel I226-V port for IPv4 networking with `ping` and `udpcat`. [v5.0 release notes](https://github.com/xiebaoma/minux/releases/tag/v5.0) · [Roadmap](docs/ROADMAP.md)

![Minux x86-64 running on the G31XC-N100 via COM1 serial console](docs/images/g31xc-n100-serial-shell.jpg)

*Minux x86-64 booting via UEFI on the G31XC-N100, with the COM1 interactive shell connected to macOS.*

## Quick start

Install the build tools for your host, then run the default RISC-V target in QEMU. [Build guide](docs/BUILD.md)

```sh
git clone https://github.com/xiebaoma/minux.git
cd minux
make run
```

When `minux$` appears, the shell is ready. To exit QEMU, press `Ctrl+A`, then `x`.

## Acknowledgments

Linux is a major influence on Minux's kernel design. Minux implements a subset of the Linux system call ABI on RISC-V and x86-64 for its bundled user programs. Thank you to Linus Torvalds and the Linux kernel community for building and sharing a kernel that others can study. [Linux kernel source](https://github.com/torvalds/linux)
