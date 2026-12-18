# Minux v4.2 验收基线

2026-12-14 从源码提交 `b19412c3e1c6d28dd87fd7457e153e12b72376c7` 固定 v4.2 基线。QEMU 冷启动已通过。2026-12-18，G31XC-N100 使用同一对 EFI 和 ELF 文件完成实机冷启动和 Mac 串口验收。 [工控机启动步骤](BUILD.md#从工控机的-u-盘启动)

## QEMU 冷启动

在 macOS 15.7.4 arm64 上用 GNU Make 3.81、Apple Clang 17.0.0（`clang-1700.0.13.5`）、Zig 0.15.2（LLD 20.1.2）和 mtools 4.0.50 从空目录构建。QEMU 11.1.3 使用 `q35`、TCG、256 MiB RAM 和随附的 OVMF，从挂为只读虚拟 USB 的 64 MiB FAT32 镜像启动。每次启动复制新的 OVMF 变量文件。 [构建说明](BUILD.md#macos-构建与启动-x86-64)

COM1 日志中的 Minux 输出如下。实机验收时记录实际的描述符数、常规内存页数和 RSDP 地址，这些值随固件及内存布局变化。

```text
Minux v4.2 UEFI loader
Minux: entering x86-64 kernel
Minux v4.2 x86-64 kernel entered
Minux: UEFI descriptors=0x0000000000000062 conventional pages=0x000000000000cf51 ACPI RSDP=0x000000000f77e014
```

## 启动文件

从 FAT32 镜像提取的两份文件与构建产物逐字节一致。从固定提交独立重建也得到了相同的 EFI 和 ELF 文件。

| 构建产物 | U 盘路径 | SHA-256 |
|---|---|---|
| `BOOTX64.EFI` | `EFI/BOOT/BOOTX64.EFI` | `437284db54a05827431c86f29ebd7b4ea6e06ceebe5432ccc62c47a7169eaf23` |
| `minux.elf` | `EFI/BOOT/MINUX.ELF` | `823dc7b57bd4858a7d57b5f0f627db0f17d33ef4031f02098b6b745d63ad118a` |

本机在 `build-x86_64/baseline-v4.2/` 保留了这对文件、`boot-fat32.img`、原始 `com1.log`、`SOURCE_COMMIT` 和 `SHA256SUMS`。实机验收时将这对文件复制到 U 盘并核对 SHA-256，再记录 Mac 收到的 COM1 日志。

## 实机冷启动

2026-12-18，G31XC-N100 主板标识 `NUC32R`，BIOS 版本 5.27。Ubuntu 的 `/proc/tty/driver/serial` 确认 COM1 为 16550A UART，端口 `0x3f8`、IRQ 4。Mac 使用 Prolific USB 转串口适配器（`067b:23a3`），在 macOS 15.7.4 启用官方 PL2303 Serial 驱动后出现 `/dev/cu.PL2303G-USBtoUART140`，以 115200 波特、8N1 接收 Ubuntu 的硬件对照输出，确认串口链路。

工控机从 KINGSTON U 盘（MBR 分区、FAT32）以 UEFI 方式启动。启动前核对 `BOOTX64.EFI` 和 `MINUX.ELF` 的 SHA-256，均与本基线相同。COM1 实测输出为：

```text
Minux v4.2 x86-64 kernel entered
Minux: UEFI descriptors=0x000000000000004a conventional pages=0x00000000001ea2bd ACPI RSDP=0x0000000075648014
```

固件交接提供 74 个内存描述符、2,007,741 个常规内存页（约 7.659 GiB）和有效的 ACPI RSDP 地址，随后内核按本版本的入口逻辑停机。原始串口日志保存在 `build-x86_64/hardware-20261218/com1/ubuntu-154752.log` 和 `build-x86_64/hardware-20261218/com1/v4.2-155309.log`。

## 从固定提交复现

在仓库根目录运行。QEMU 打印内核入口和内存图后，按 Ctrl-A 再按 `x` 退出。

```sh
check_dir=$(mktemp -d /tmp/minux-v4.2.XXXXXX)
mkdir "$check_dir/src"
git archive b19412c3e1c6d28dd87fd7457e153e12b72376c7 | tar -xf - -C "$check_dir/src"
(
    cd "$check_dir/src" || exit 1
    make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/build" all || exit 1
    shasum -a 256 "$check_dir/build/BOOTX64.EFI" "$check_dir/build/minux.elf"
    make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/build" run 2>&1 | tee "$check_dir/com1.log"
)
```
