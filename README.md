# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**Minux v3.0** 支持通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动。相较于 v2.0，v3.0 精简了按盘分组的测试输出，实现块设备扇区写入与缓存一致性，支持在 `/disk` 的可写 ext2 镜像中持久化创建、覆盖和截短普通文件，并补齐最小标准流接口、移植集成 suckless sbase 0.1 的 `cksum`。[Minux v3.0 发布页](https://github.com/xiebaoma/minux/releases/tag/v3.0)

## 快速开始

配置好宿主机工具链后（支持 macOS / Linux 与 Windows x64 原生启动），直接编译并在 QEMU 中运行：

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

首次运行会构建内核并创建默认数据盘 `build/disk.ext2` 挂载到 `/disk`，后续启动自动复用同一镜像（按 Ctrl-A 再按 `x` 退出 QEMU）。各平台依赖安装、Windows 原生构建、自定义磁盘与 GDB 调试说明见 [构建与运行指南](docs/BUILD.md)。

## 回归测试

`make test` 在 `build/test/` 下独立构建自测镜像并使用临时副本运行，不改动 `build/disk.ext2`。v3.0 双盘回归各通过 28 组、993 项内核检查、块层落盘校验与串口 `cksum` 回归（磁盘子程序分别返回 42 和 73），并在同一张临时镜像上完成写入、重启读回和宿主机 `e2fsck -fn` 验收（`make test V=1` 查看完整日志）。[v3.0 发布基线](docs/BASELINE-v3.0.md) · [路线图](docs/ROADMAP.md)

## 当前限制

- 正式支持的平台为 QEMU `virt` 上的单 hart RV64。用户程序使用静态 ELF64 和 RV64 软浮点 ABI。内核实现 24 个 Linux RV64 系统调用，按 Minux 支持的参数和标志运行。[系统调用支持表](docs/TRAP.md#系统调用与用户异常) · [ELF 加载](docs/MM.md#v06-静态-elf-与初始栈)
- `mmap` 支持私有匿名映射。`/tmp` 使用易失的 ramfs。可写 ext2 支持在已有目录中创建、覆盖和截短普通文件，支持直接块和一级间接块，1 KiB 块的镜像单文件上限为 268 KiB。[内存管理](docs/MM.md#v12-私有匿名映射与-vma-拆分) · [文件系统](docs/FS.md#启动和挂载)
- shell 支持简单命令、前台管道及 `<`、`>`。变量展开、通配符、后台作业和追加重定向留待后续版本。[Shell 管道与用户工具](docs/FS.md#shell-管道与用户工具)
