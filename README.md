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

## 回归测试

`make test` 在 `build/test/` 下独立构建自测镜像并使用临时副本运行，不改动 `build/disk.ext2`。v3.1 双盘回归各通过 29 组、1309 项内核检查、块层落盘校验、用户态 libc/工具链探针与串口集成回归（磁盘子程序分别返回 42 和 73），并在同一张临时镜像上完成内核写入、shell 工具链写入、只读重启读回校验与宿主机 `e2fsck -fn` 验收（`make test V=1` 查看完整日志）。[v3.1 验收记录](docs/FS.md#v31-发布回归) · [v3.0 发布基线](docs/BASELINE-v3.0.md) · [路线图](docs/ROADMAP.md)

## 当前限制

- 正式支持的平台为 QEMU `virt` 上的单 hart RV64。用户程序使用静态 ELF64 和 RV64 软浮点 ABI。内核实现 30 个 Linux RV64 系统调用，按 Minux 支持的参数和标志运行。[系统调用支持表](docs/TRAP.md#系统调用与用户异常) · [ELF 加载](docs/MM.md#v06-静态-elf-与初始栈)
- `mmap` 支持私有匿名映射。`/tmp` 使用易失的 ramfs。可写 ext2 支持文件读写追加截短与目录增删改、延迟回收和写故障回滚，支持直接块和一级间接块，1 KiB 块的镜像单文件上限为 268 KiB。[内存管理](docs/MM.md#v12-私有匿名映射与-vma-拆分) · [文件系统](docs/FS.md#启动和挂载)
- shell 支持简单命令、前台管道及 `<`、`>`、`>>` 重定向。变量展开、通配符和后台作业留待后续版本。[Shell 管道与用户工具](docs/FS.md#shell-管道与用户工具)
