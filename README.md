# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**Minux v3.0** 支持通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动。相较于 v2.0，v3.0 精简了按盘分组的测试输出，实现块设备扇区写入与缓存一致性，支持在 `/disk` 的可写 ext2 镜像中持久化创建、覆盖和截短普通文件，并补齐最小标准流接口、移植集成 suckless sbase 0.1 的 `cksum`。[Minux v3.0 发布页](https://github.com/xiebaoma/minux/releases/tag/v3.0)

## 构建依赖

| 组件 | 已验证版本 |
|---|---|
| RISC-V 交叉编译工具链（GCC + binutils） | GCC 16.2.0 / binutils 2.47 |
| QEMU（`qemu-system-riscv64`） | 11.1.3 |
| cpio | 支持 `-o -H newc`（macOS 系统自带） |
| e2fsprogs（宿主机制作和校验 ext2 镜像） | 1.47.4 |
| GNU Make | 3.81 及以上 |
| Python 3（生成磁盘镜像、运行集成测试） | 3.9 及以上 |

## 构建与运行

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

`make run` 构建内核 `build/minux.elf`，默认创建并在后续启动时复用数据盘 `build/disk.ext2`（`make clean` 会清理 `build/`；用 `make run DISK=/path/to/data.ext2` 可挂载并复用已有的数据盘镜像）。符合可写条件的 ext2 镜像挂载到 `/disk` 后，可以在已有目录中创建、覆盖和截短普通文件。[可写镜像范围](docs/FS.md#v23-首批可写范围与验收)

在 Minux shell 中写入 `/disk/note`，并用 `cksum` 查看文件或标准输入的 CRC 校验值和字节数：

```sh
echo minux > /disk/note
cksum /disk/note
cat /disk/note | cksum
```

两条 `cksum` 命令都输出 `681398194 6`，第一条还在行尾输出文件名。按 Ctrl-A 再按 `x` 正常退出 QEMU，再次执行 `make run` 会复用同一张镜像，`cat /disk/note` 仍输出 `minux`，再次运行 `cksum /disk/note` 得到相同结果。

### Windows x64 原生启动

Windows 同样运行 `make run`。启动脚本用 Zig 交叉编译 `build/windows/minux.elf`，用 Windows 自带的 `tar.exe` 打包 initramfs，再用原生 QEMU 启动。首次启动创建 `build/disk.ext2` 并挂载到 `/disk`，后续启动直接复用这个文件。

首次使用需要 [Zig 0.15.2](https://ziglang.org/download/0.15.2/zig-x86_64-windows-0.15.2.zip)、[Windows 版 QEMU](https://www.qemu.org/download/#windows)、[Git for Windows](https://gitforwindows.org/) 的 `sh.exe`、GNU Make 和 [Python 3](https://www.python.org/downloads/windows/)。把这些工具加入 `PATH`，或用 `MINUX_ZIG_DIR`、`MINUX_QEMU_DIR`、`MINUX_SH_DIR` 指定工具目录，用 `MINUX_MAKE`、`MINUX_PYTHON` 指定可执行文件。Python 只在创建默认镜像时使用。

在仓库目录打开 PowerShell。

```powershell
make run
```

如果 GNU Make 的命令叫 `mingw32-make`，也可以运行 `mingw32-make run` 或 `.\tools\windows.cmd`。出现 `minux$` 后即可输入命令。按 `Ctrl+A`，再按 `X` 退出 QEMU。运行 `.\tools\windows.cmd --build-only` 只编译内核，运行 `.\tools\windows.cmd --no-disk` 使用内存文件系统。

要继续使用 macOS 上的数据，退出两边的 QEMU 后复制 Mac 上实际挂载的镜像。可以用 `--disk` 挂载复制过来的文件；默认的 `build/disk.ext2` 也可以在首次启动前从 Mac 复制过来。

```powershell
.\tools\windows.cmd --disk '.\build\mac-disk.ext2'
```

Minux 把镜像挂载到 `/disk`。每次启动使用同一个可写镜像即可保留内容。清理 `build/` 前先备份其中的 `disk.ext2`。

## 回归测试

`make test` 在 `build/test/` 下独立构建自测镜像，每次运行都使用模板镜像的临时副本，不改动 `build/disk.ext2` 和测试模板盘。v3.0 两张测试盘各通过 28 组、993 项内核检查、块层落盘校验和串口回归，磁盘子程序分别返回 42 和 73；串口回归用宿主机的 `cksum` 核对磁盘文件、管道、空文件和缺失文件用例。随后脚本在同一张临时镜像上完成写入、关机、重启读回和宿主机 `e2fsck -fn` 验收。[v3.0 发布基线](docs/BASELINE-v3.0.md) · [路线图](docs/ROADMAP.md)

测试按盘显示各套件通过数，失败时展开断言，串口超时时显示最后收到的输出。用 `make test V=1` 可查看完整构建和串口日志，`make test-ext2-persistence` 可单独运行重启验收。[v2.3 验收记录](docs/FS.md#v23-发布回归) · [v2.4 验收记录](docs/FS.md#v24-发布回归)

## 当前限制

- 正式支持的平台为 QEMU `virt` 上的单 hart RV64。用户程序使用静态 ELF64 和 RV64 软浮点 ABI。内核实现 24 个 Linux RV64 系统调用，按 Minux 支持的参数和标志运行。[系统调用支持表](docs/TRAP.md#系统调用与用户异常) · [ELF 加载](docs/MM.md#v06-静态-elf-与初始栈)
- `mmap` 支持私有匿名映射。`/tmp` 使用易失的 ramfs。可写 ext2 支持在已有目录中创建、覆盖和截短普通文件，支持直接块和一级间接块，1 KiB 块的镜像单文件上限为 268 KiB。[内存管理](docs/MM.md#v12-私有匿名映射与-vma-拆分) · [文件系统](docs/FS.md#启动和挂载)
- shell 支持简单命令、前台管道及 `<`、`>`。变量展开、通配符、后台作业和追加重定向留待后续版本。[Shell 管道与用户工具](docs/FS.md#shell-管道与用户工具)
