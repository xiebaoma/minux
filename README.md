# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**Minux v3.1** 支持通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动。在 v3.0 可写 ext2 持久化文件的基础上，v3.1 新增 6 个文件元数据与目录变更系统调用（共 30 个），实现 ramfs 与可写 ext2 的建删目录、重命名覆盖、打开中文件延迟回收及逐扇区写故障回滚，支持 `O_APPEND` 与 shell `>>` 追加重定向，扩展 libc 缓冲标准流、格式化/数值解析与自研 POSIX `<regex.h>`，并在 `user/` 下原生实现 `mkdir`、`rm`、`cp`、`mv`、`head`、`tail`、`grep`、`tee`、`cksum` 等完整常用命令集。[v3.1 验收记录](docs/FS.md#v31-发布回归) · [路线图](docs/ROADMAP.md)

## 快速开始

配置好宿主机工具链后（支持 macOS / Linux 与 Windows x64 原生启动），直接编译并在 QEMU 中运行：

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

首次运行会构建内核并创建默认数据盘 `build/disk.ext2` 挂载到 `/disk`，后续启动自动复用同一镜像（按 Ctrl-A 再按 `x` 退出 QEMU）。各平台依赖安装、Windows 原生构建、自定义磁盘与 GDB 调试说明见 [构建与运行指南](docs/BUILD.md)。
