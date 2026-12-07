# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**Minux v3.2** 通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动，支持 34 个 RV64 系统调用。本版加入单调时钟、可中断睡眠、管道非阻塞读写和 TTY 非阻塞读取，`ppoll` 支持管道与 TTY，每进程可打开 64 个 fd。只读 `/proc` 提供内存、运行时间和进程状态，shell 中可直接运行 `free`、`uptime`、`ps`。交互环境提供命令历史、Tab 补齐和 `clear`，`/disk` 提供可写的 ext2 持久存储。 [v3.2 验收记录](docs/FS.md#v32-发布回归) · [系统调用](docs/TRAP.md#系统调用与用户异常) · [路线图](docs/ROADMAP.md)

## 快速开始

配置好宿主机工具链后（支持 macOS / Linux 与 Windows x64 原生启动），直接编译并在 QEMU 中运行：

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

首次运行会构建内核并创建默认数据盘 `build/disk.ext2` 挂载到 `/disk`，后续启动自动复用同一镜像（按 Ctrl-A 再按 `x` 退出 QEMU）。各平台依赖安装、Windows 原生构建、自定义磁盘与 GDB 调试说明见 [构建与运行指南](docs/BUILD.md)。

进入 `minux$` 提示符后，可查看内存、运行时间和当前进程。 [procfs 与状态命令](docs/FS.md#v32-只读-procfs)

```sh
free
uptime
ps
```
