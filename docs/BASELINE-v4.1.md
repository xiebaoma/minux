# Minux v4.1 验收记录

2026-12-11 在 macOS 15.7.4 arm64 上用 GNU Make 3.81 和 QEMU 11.1.3 验证 v4.1。x86-64 使用 Apple Clang 17.0.0、Zig 0.15.2 内置的 LLD 20.1.2 和 mtools 4.0.50。RISC-V 使用 GCC 16.2.0、binutils 2.47.20260726、Python 3.9.6、e2fsprogs 1.47.4 和 OpenSBI 1.8.1。 [工具依赖和启动说明](BUILD.md#macos-构建与启动-x86-64)

## x86-64 空目录构建与冷启动

- 从空目录构建 `BOOTX64.EFI` 和 64 MiB 的 `boot-fat32.img`。文件头确认为 x86-64 PE32+ EFI Application，子系统是 `0x000a`。从镜像的 `EFI/BOOT/BOOTX64.EFI` 提取出来的文件与独立产物逐字节一致。
- QEMU `q35` 使用 TCG、256 MiB RAM 和 Homebrew QEMU 附带的 OVMF（`edk2-stable202408-prebuilt.qemu.org`）。冷启动使用全新的固件变量副本。OVMF 自动从虚拟 USB 加载探针，终端打印 `Minux v4.1 UEFI probe`，随后进入固件的 `UiApp` 菜单。
- 在镜像副本中替换 EFI 文件后重新冷启动，OVMF 显示测试标记 `Minux v4.1 UEFI probe replacement check`。原镜像和固件模板的 SHA-256 保持一致。
- 在 QEMU 监控器用 `info block` 核对镜像为只读，用 `info registers` 读出 `RIP`。附加 `-d guest_errors -D` 启动时创建了日志，本次启动的日志为空。 [替换与调试步骤](BUILD.md#在镜像副本中替换-efi-文件)

## RISC-V 默认 `make run`

从默认构建路径启动 QEMU `virt`，OpenSBI 进入 Minux，`/init` 回收退出码为 42 的磁盘子程序后进入 `minux$`。在 shell 中执行 `echo minux | wc -l` 得到 `1`，随后通过 Ctrl-A、`x` 退出 QEMU。

## RISC-V `make test all`

保持默认架构，在独立的空 `ARCH_BUILD_DIR` 执行 `make -j4 test all`，退出状态为 0。架构选择检查 7 项通过。测试使用测试盘副本，并生成了 ARP、ICMP 和 UDP 抓包。

| 场景 | 结果 |
|---|---|
| `disk.ext2` | 1399/1399 项内核检查通过，串口和 Unix 工具回归通过，磁盘子程序返回 42 |
| `disk-alt.ext2` | 1399/1399 项内核检查通过，串口和 Unix 工具回归通过，磁盘子程序返回 73 |
| QEMU 用户网络 | 557/557 项内核检查通过，回环、网关 ICMP、宿主机双向 UDP 和 `udpcat` 落盘重启通过 |
| ext2 持久化 | 内核写入 7/7、只读重启读回 4/4，shell 工具写入后重启校验值一致，宿主机 `e2fsck -fn` 返回 0 |

## 从空目录复现

在仓库根目录执行。两套构建使用不同的目录。每次交互启动可按 Ctrl-A、`x` 退出后继续执行下一条命令。

```sh
mkdir -p build
check_dir=$(mktemp -d build/v4.1-check.XXXXXX)

make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86_64" probe
mdir -i "$check_dir/x86_64/probe/boot-fat32.img" ::/EFI/BOOT
make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86_64" run \
    UEFI_IMAGE="$check_dir/x86_64/probe/boot-fat32.img"

make -j4 test all ARCH_BUILD_DIR="$check_dir/riscv" PCAP="$check_dir/riscv/network.pcap" V=1
make run ARCH_BUILD_DIR="$check_dir/riscv"
```
