# Minux

[English](README.md) | 简体中文

<img src="docs/images/minux-logo.svg" alt="Minux Logo" width="360">

Minux 是一个采用宏内核设计的小型类 Unix 操作系统。项目最初是为了动手学习和研究操作系统的内部机制。随着 Minux 从一个能启动的内核发展成自带用户态环境的系统，开发也逐步走向工程化，建立了自动化回归测试，编写了设计文档，并为各版本记录了验收标准和结果。

RISC-V 版本可以在 QEMU 中进入交互式 shell，提供自带的 libc、ext2 持久存储，以及支持 UDP 和 ICMP Echo 的 IPv4 网络。x86-64 版本通过 UEFI 启动，从内置 initramfs 进入 COM1 串口 shell。在 G31XC-N100 工控机上，Minux 可以通过 Intel I226-V 网口与 Mac 双向 `ping`，用 `udpcat` 收发 UDP 数据报。 [v5.0 发布基线](docs/BASELINE-v5.0.md) · [路线图](docs/ROADMAP.md)

![Minux x86-64 在 G31XC-N100 实机上运行并通过 COM1 串口连接 macOS](docs/images/g31xc-n100-serial-shell.jpg)

*Minux x86-64 通过 UEFI 在 G31XC-N100 实机启动，并在 macOS 串口终端运行 COM1 交互式 shell。*

## 快速开始

准备好宿主机的构建工具后，在 QEMU 中运行默认的 RISC-V 版本。 [构建与运行指南](docs/BUILD.md)

```sh
git clone https://github.com/xiebaoma/minux.git
cd minux
make run
```

看到 `minux$` 提示符后即可使用 shell。按 `Ctrl+A`，再按 `x` 退出 QEMU。

## 致谢

Linux 深刻影响了 Minux 的内核设计。Minux 在 RISC-V 和 x86-64 上为自带的用户程序实现了 Linux 系统调用 ABI 的一部分。感谢 Linus Torvalds 和 Linux 内核社区持续以开源方式开发 Linux，让我们有机会阅读和研究一个经过长期实践的内核。 [Linux 内核源码](https://github.com/torvalds/linux)
