# Minux v4.0 发布基线

2026-12-11 在 macOS 15.7.4 arm64 上从空构建目录验证了 Minux v4.0。使用 GCC 16.2.0、binutils 2.47.20260726、QEMU 11.1.3、e2fsprogs 1.47.4、GNU Make 3.81 和 Python 3.9.6。客体使用 OpenSBI 1.8.1 和 QEMU RISC-V `virt`，配置为单 hart、128 MiB RAM。 [构建依赖](BUILD.md#构建依赖) · [系统调用与 libc](TRAP.md#系统调用与用户异常)

v4.0 的网络验收范围为单机 QEMU。默认启动提供 `lo`（`127.0.0.1`），启用 QEMU 用户网络后提供 `eth0`（`10.0.2.15/24`，网关 `10.0.2.2`）。网络栈支持 IPv4 单播、ICMP Echo 和 UDP，MTU 为 1500，单个 UDP 负载最大 1472 字节。宿主机通过本机 `127.0.0.1` 的转发端口收发。 [网络设计与限制](NET.md#范围与分层结构) · [抓包复现](NET.md#qemu-eth0-抓包与冷启动复现)

## 全量回归

从空的 `ARCH_BUILD_DIR` 执行 `make -j4 test all`，构建与链接无告警，退出状态为 0。五项构建检查覆盖默认架构、正式与自测构建隔离、未知架构、Windows 启动命令及 QEMU 网络参数。双盘、网络和持久化回归均在测试模板盘的副本上执行。

| 场景 | 内核自测 | 端到端验收 |
|---|---:|---|
| `disk.ext2` | 42 组，1399/1399 通过 | 串口、Unix 工具、扇区读回通过，磁盘子程序返回 42 |
| `disk-alt.ext2` | 42 组，1399/1399 通过 | 串口、Unix 工具、扇区读回通过，磁盘子程序返回 73 |
| QEMU 用户网络 | 20 组，557/557 通过 | 回环、网关 ICMP Echo、宿主机双向 UDP、`udpcat` 及 `pcap` 校验通过 |

- 两张盘均通过原生 Unix 工具与 libc 回归、`/proc` 状态命令、shell 多级管道及 Ctrl-C 恢复。每张盘均通过 64 帧 virtio-net 往返、ARP 超时后重解析和扇区写入回读。 [串口与双盘回归](../tests/test_uart_irq.py)
- QEMU 用户网络验证宿主机发起和客体发起的 UDP 往返，逐字节比较 17 和 1472 字节负载，并核对套接字关闭后队列、页帧和 slab 对象回收。`udpcat` 验证 0、17 和 1472 字节、超长拒绝、接收超时、Ctrl-C 后重绑，以及管道落盘后只读重启的字节与 `cksum`。抓包核对了 ARP、ICMP 和 UDP。 [网络回归](../tests/test_qemu_network.py)
- 独立 ext2 验收通过内核写入（7/7）、只读重启读回（4/4）和 shell 工具落盘与重启，宿主机 `e2fsck -fn` 返回 0。 [ext2 持久化回归](../tools/test_ext2_persistence.py)

## 正式镜像验收

用 `make run UDP_PORT=… PCAP=…` 启动同一构建目录下的正式 `minux.elf`。`/init` 回收退出码为 42 的磁盘子程序后进入 `minux$`。回环 `127.0.0.1` 和网关 `10.0.2.2` 各收回一条 ICMP Echo Reply。宿主机发送 `minux v4.0 udp` 加换行，客体用 `udpcat | tee | cksum` 将数据写到 `/disk/v40-release-note`，输出 `131052792 15`。客体再从该文件向宿主机回发，宿主机核对了全部 15 个字节。

用 Ctrl-A 再按 `x` 退出 QEMU 后，通过 `make run` 复用同一数据盘。`cat /disk/v40-release-note` 读回原始文本，`cksum /disk/v40-release-note` 输出 `131052792 15 /disk/v40-release-note`。再次退出后，宿主机 `e2fsck -fn` 返回 0。 [宿主机联调用法](BUILD.md#用-udpcat-和宿主机交换数据报)

## 复现

安装构建依赖后，在宿主机执行以下命令。`build/release-check` 用作空构建目录。

```sh
git clone --branch v4.0 https://github.com/xiebaoma/minux.git
cd minux
make -j4 test all ARCH_BUILD_DIR=build/release-check PCAP=build/release-check/network.pcap V=1
make run ARCH_BUILD_DIR=build/release-check UDP_PORT=42001 PCAP=build/release-check/eth0.pcap
```

在 Minux shell 中执行以下命令。

```sh
ping -c 1 127.0.0.1
ping -c 1 10.0.2.2
udpcat -l -W 30 10.0.2.15 42001 | tee /disk/v40-release-note | cksum
```

另开宿主机终端，发送数据并核对校验值。

```sh
python3 -c 'import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.sendto(b"minux v4.0 udp\n", ("127.0.0.1", 42001))'
printf 'minux v4.0 udp\n' | cksum
```

反向收发可按构建指南启动宿主机监听，再在 Minux 中运行 `udpcat 10.0.2.2 42002 < /disk/v40-release-note`。退出后运行 `make run ARCH_BUILD_DIR=build/release-check`，核对 `cat` 和 `cksum`，再次退出并在宿主机运行 `e2fsck -fn build/release-check/disk.ext2`。 [宿主机监听命令](BUILD.md#用-udpcat-和宿主机交换数据报)
