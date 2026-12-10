# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**Minux v4.0** 通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动，支持 38 个 RV64 系统调用。网络发布范围为单机 QEMU 下的 IPv4 单播、UDP 和 ICMP Echo，提供回环和静态配置的 virtio-net 接口。用 `ping` 检查回环和网关，用 `udpcat` 在 shell 管道中收发 UDP 数据报，或通过 QEMU 本机端口转发与宿主机交换数据。 [发布基线](docs/BASELINE-v4.0.md) · [网络设计与限制](docs/NET.md) · [系统调用与 libc 接口](docs/TRAP.md#系统调用与用户异常) · [路线图](docs/ROADMAP.md)

只读 `/proc` 提供内存、运行时间和进程状态，shell 中可直接运行 `free`、`uptime`、`ps`。交互环境提供命令历史、Tab 补齐和 `clear`，`/disk` 提供可写的 ext2 持久存储。

## 快速开始

配置好宿主机工具链后（支持 macOS / Linux 与 Windows x64 原生启动），直接编译并在 QEMU 中运行：

```bash
git clone --branch v4.0 https://github.com/xiebaoma/minux.git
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

使用 `make run NET=1` 启用 QEMU 用户网络后，可在 shell 中运行 `ping -c 1 10.0.2.2`；附加 `PCAP=build/eth0.pcap` 可保存 `eth0` 原始以太网抓包。回环地址 `127.0.0.1` 在默认启动模式下可用。 [网络设计](docs/NET.md) · [构建与测试说明](docs/BUILD.md#macos--linux-构建与启动)

使用 `make run UDP_PORT=42001` 可将宿主机 `127.0.0.1:42001` 的 UDP 数据报转发给客体。进入 Minux 后可用 `udpcat -l -W 30 10.0.2.15 42001 | tee /disk/udp-note | cksum` 接收数据、保存到磁盘并计算校验值。 [宿主机双向收发示例](docs/BUILD.md#用-udpcat-和宿主机交换数据报)
