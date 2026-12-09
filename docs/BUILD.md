# 构建与运行

本文档说明在 macOS / Linux 与 Windows x64 宿主机上构建、运行和调试 Minux 的方法。

## 构建依赖

macOS 与 Linux 使用 RISC-V 交叉编译工具链和宿主机 `e2fsprogs` 构建：

| 组件 | 已验证版本 |
|---|---|
| RISC-V 交叉编译工具链（GCC + binutils） | GCC 16.2.0 / binutils 2.47 |
| QEMU（`qemu-system-riscv64`，含用户网络后端） | 11.1.3 |
| cpio | 支持 `-o -H newc`（macOS 系统自带） |
| e2fsprogs（宿主机制作和校验 ext2 镜像） | 1.47.4 |
| GNU Make | 3.81 及以上 |
| Python 3（生成磁盘镜像、运行集成测试） | 3.9 及以上 |

## macOS / Linux 构建与启动

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

`make run` 构建内核 `build/minux.elf`，默认创建并在后续启动时复用数据盘 `build/disk.ext2`。符合可写条件的 ext2 镜像挂载到 `/disk` 后，可以在已有目录中创建、覆盖和截短普通文件。[可写镜像范围](FS.md#v23-首批可写范围与验收)

在 Minux shell 中写入 `/disk/note`，并用 `cksum` 查看文件或标准输入的 CRC 校验值和字节数：

```sh
echo minux > /disk/note
cksum /disk/note
cat /disk/note | cksum
```

两条 `cksum` 命令都输出 `681398194 6`，第一条还在行尾输出文件名。按 Ctrl-A 再按 `x` 正常退出 QEMU，再次执行 `make run` 会复用同一张镜像，`cat /disk/note` 仍输出 `minux`，再次运行 `cksum /disk/note` 得到相同结果。

常用构建与调试目标：

| 命令 | 说明 |
|---|---|
| `make` / `make all` | 编译内核 `build/minux.elf` 并生成默认数据盘 `build/disk.ext2` |
| `make run` | 构建并在 QEMU 中启动（`DISK=/path/to/data.ext2` 挂载已有镜像；`DISK=` 无盘使用内存文件系统启动） |
| `make run NET=1` | 启用 QEMU 用户网络，`eth0` 使用静态地址 `10.0.2.15/24` 和网关 `10.0.2.2` |
| `make debug` | 启动 QEMU 并暂停（`-s -S`），等待 GDB 连接 `localhost:1234` |
| `make dump` | 将内核反汇编输出到 `build/minux.asm` |
| `make test` | 在 `build/test/` 下运行双盘、串口、QEMU 用户网络和 ext2 重启回归，`V=1` 查看完整日志 |
| `make test-network` | 单独运行 QEMU 用户网络验收 |
| `make test-ext2-persistence` | 单独运行 ext2 写入及重启验收 |
| `make clean` | 清理 `build/` 目录（清理前请先备份需保留的 `build/disk.ext2`） |

`lo` 使用 `127.0.0.1`。在 Minux shell 中运行 `ping -c 1 127.0.0.1` 测回环，启用 `NET=1` 后可运行 `ping -c 2 -W 1 10.0.2.2` 测网关。`-c` 指定发包次数，省略时持续发送，按 Ctrl-C 返回 shell。`-W` 指定每包等待秒数，默认 1 秒。命令接受数字 IPv4 地址，以单调时钟计算 RTT。有限次数运行全部收到应答时返回 0，有超时返回 1，参数或系统错误返回 2。

`make test-network` 检查内核 ICMP Echo、shell 中 `ping` 的收发、超时和 Ctrl-C，以及 UDP 双向收发和内存回收。宿主机脚本在 `127.0.0.1` 动态分配 UDP 端口，客体向网关地址 `10.0.2.2` 发起一组往返，宿主机经 `hostfwd=udp` 向客体 `10.0.2.15` 发起另一组往返。两条路径逐字节核对 17 字节和 1472 字节的负载。

发布验收可使用空的 `ARCH_BUILD_DIR`。例如，`make test all ARCH_BUILD_DIR=build/release-check V=1` 在单独目录构建自测和正式镜像，磁盘回归使用测试镜像副本。 [v3.3 验收记录](ROADMAP.md#v33-发布验收)

## Windows x64 原生启动

Windows 同样运行 `make run`。启动脚本用 Zig 交叉编译 `build/windows/minux.elf`，用 Windows 自带的 `tar.exe` 打包 initramfs，再用原生 QEMU 启动。首次启动创建 `build/disk.ext2` 并挂载到 `/disk`，后续启动直接复用这个文件。

首次使用需要 [Zig 0.15.2](https://ziglang.org/download/0.15.2/zig-x86_64-windows-0.15.2.zip)、[Windows 版 QEMU](https://www.qemu.org/download/#windows)、[Git for Windows](https://gitforwindows.org/) 的 `sh.exe`、GNU Make 和 [Python 3](https://www.python.org/downloads/windows/)。把这些工具加入 `PATH`，或用 `MINUX_ZIG_DIR`、`MINUX_QEMU_DIR`、`MINUX_SH_DIR` 指定工具目录，用 `MINUX_MAKE`、`MINUX_PYTHON` 指定可执行文件。Python 只在创建默认镜像时使用。

在仓库目录打开 PowerShell：

```powershell
make run
```

如果 GNU Make 的命令叫 `mingw32-make`，也可以运行 `mingw32-make run` 或 `.\tools\windows.cmd`。出现 `minux$` 后即可输入命令。按 `Ctrl+A`，再按 `X` 退出 QEMU。运行 `.\tools\windows.cmd --build-only` 只编译内核，运行 `.\tools\windows.cmd --no-disk` 使用内存文件系统。

要继续使用 macOS 上的数据，退出两边的 QEMU 后复制 Mac 上实际挂载的镜像。可以用 `--disk` 挂载复制过来的文件；默认的 `build/disk.ext2` 也可以在首次启动前从 Mac 复制过来：

```powershell
.\tools\windows.cmd --disk '.\build\mac-disk.ext2'
```

Minux 把镜像挂载到 `/disk`。每次启动使用同一个可写镜像即可保留内容。清理 `build/` 前先备份其中的 `disk.ext2`。
