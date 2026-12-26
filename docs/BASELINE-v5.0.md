# Minux v5.0 发布基线

Minux v5.0 支持在 x86-64 工控机上从 UEFI 启动，使用串口 shell 和物理网口。RISC-V 继续以 QEMU `virt` 为运行平台，支持持久化 ext2 数据盘。两个架构共用 IPv4 协议栈和 `ping`、`udpcat`。网络范围为静态 IPv4 单播、ARP、ICMP Echo 和 UDP，单个 UDP 数据报最多携带 1472 字节。

## 启动与支持范围

[下载 v5.0](https://github.com/xiebaoma/minux/releases/tag/v5.0) 后，将两个压缩包和校验文件放入同一目录，运行 `shasum -a 256 -c SHA256SUMS` 校验两个压缩包。Linux 也可用 `sha256sum -c SHA256SUMS`。

| 下载包 | 内容和用法 |
|---|---|
| `minux-v5.0-x86_64.zip` | `boot-fat32.img` 是 QEMU 验证过的 FAT32 启动镜像。制作实体启动盘时，将包中的 `EFI` 目录复制到 FAT32 U 盘根目录。引导器 `EFI/BOOT/BOOTX64.EFI` 和内核 `EFI/BOOT/MINUX.ELF` 应配套更新。 |
| `minux-v5.0-riscv64.zip` | QEMU RV64 正式内核 `minux.elf` 和初始数据盘 `disk.ext2`。请解压到新目录，避免覆盖已有数据盘。下载版 ELF 已去除调试信息，所有加载段的内容与构建结果一致。 |

**x86-64** 在 QEMU `q35` + OVMF 和 G31XC-N100 上验证。COM1 使用 115200、8N1，关闭软件流控。根文件系统在内存中，重启后会丢失本次写入。QEMU 覆盖回环，物理网络使用实机首张 Intel I226-V（`0000:01:00.0`）的单对收发队列。驱动要求固件允许直接 DMA，详见 [硬件支持与限制](HWINFO.md)。

Mac 直连时，复制 `MINUX.CFG.example` 为 U 盘上的 `EFI/BOOT/MINUX.CFG`，内容为 `minux.ip=192.168.77.2/24`。Mac 同网段对端使用 `192.168.77.1/24`，无需网关。重启后在串口核对 `IPv4: eth0`，运行 `ping -c 2 192.168.77.1`。完整验收按 [实机网络步骤](BUILD.md#x86-64-实机-ipv4icmpudp-验收) 操作，脚本会在首次 ARP 超时后配置 Mac 地址。

**RISC-V** 在 QEMU `virt` 上使用一个 hart 和 128 MiB 内存。解压后在含内核和数据盘的目录运行：

```sh
qemu-system-riscv64 -machine virt -nographic -bios default -m 128M -smp 1 \
  -global virtio-mmio.force-legacy=false -kernel minux.elf \
  -drive if=none,id=vd0,format=raw,file=disk.ext2 -device virtio-blk-device,drive=vd0
```

## 构建与复现

在 macOS arm64 上使用 GNU Make 3.81、Apple Clang 17.0.0、Zig 0.15.2、RISC-V GCC 16.2.0、Python 3.9.6 和 QEMU 11.1.3。另需 `cpio`、mtools、OVMF 和 e2fsprogs。详见 [构建与运行](BUILD.md)。

```sh
git clone --branch v5.0 --depth 1 https://github.com/xiebaoma/minux.git
cd minux
make -j4 ARCH=x86_64 all igc-test
make -j4 ARCH=x86_64 test
make -j4 all
make -j4 test
```

## 验收结果

从空构建目录构建两个架构的正式镜像和自测镜像。两个发布压缩包分别解压后，在 QEMU 中进入 `minux$`，执行 `echo`、回环 `ping` 和 `poweroff` 均通过。

| 环境 | 通过的检查 |
|---|---|
| RISC-V QEMU | 构建检查、双盘内核和串口回归、Unix 命令、网关 ICMP、双向 UDP、静态 IPv4、ext2 写入与重启读回、宿主机 `e2fsck -fn`。 |
| x86-64 QEMU | UEFI 启动与配置、PCIe 枚举、内存、异常、时钟、抢占调度、用户态、COM1 shell、回环 ICMP 与 UDP、重启与关机。 |
| G31XC-N100 直连 Mac | 一次完整冷启动，验证串口 shell、回环、ARP 超时后重新解析、双向 ICMP 与 UDP、网线拔插恢复及关机。发送帧全部完成，关机时收发丢包和复位计数均为 0。 |

实机记录来自 v4.9 正式内核。该次串口验收通过前五项，Mac 上的 `tcpdump` 退出超时。依据 PCAP 中的 ARP 和断链前后流量划分两个时段，离线复核了 10 对 ICMP 请求与应答，以及拔线前后两个方向共 12 个 UDP 数据报。0、17、1472 字节负载逐字节一致，1473 字节输入被拒绝。后续修复了验收脚本继承的 `SIGINT` 屏蔽设置，在 Mac 上单独验证了抓包退出。本次发布采用这轮实机结果，未重复冷启动。

复验时请分别保存 QEMU 日志、实机串口 `serial.log`、`eth0.pcap` 和逐项报告。原始日志和抓包保存在本地，构建目录清理前请先归档。
