# 构建与运行

Minux 支持 RISC-V（默认）和 x86-64 两种架构，均内置带 shell 的 initramfs。在 QEMU 中看到 `minux$` 提示符即可交互，按 `Ctrl+A` 再按 `x` 退出。

## 依赖环境

通用工具：GNU Make、`cpio`（支持 `-o -H newc`）、Python 3。

- **RISC-V**：RISC-V 交叉编译工具链、`qemu-system-riscv64`。构建 `mkfs.mxfs`、`fsck.mxfs` 或运行完整回归还需宿主机 C 编译器（默认 `cc`，可用 `HOSTCC` 指定）。
- **x86-64**：`clang`、`zig`（使用 `zig lld-link`、`zig ld.lld`、`zig ar`；也可通过 `UEFI_LD` / `X86_LD` / `X86_AR` 指定独立工具）、`mtools`、`qemu-system-x86_64` 及 OVMF 固件

## 在 QEMU 上启动

### RISC-V（默认）

```sh
make run
```

构建 `build/minux.elf` 并在 QEMU 中启动。首次运行时若未指定 `DISK`，构建脚本会自动在 `build/mxfs.img` 创建并格式化一张 64 MiB 的 MXFS 数据盘，正式内核自动将其可写挂载到 `/disk`（启动日志显示 `vfs: mounted MXFS on /disk (read-write)`）；后续重启、关机再启动及修改代码重新构建均会直接复用已有 `build/mxfs.img`，不会覆盖盘上数据（执行 `make clean` 会随 `build/` 一并清理）。若传入 `DISK=/path/to/data.img` 则使用指定镜像；传入空值 `DISK=` 则无盘启动，此时 `/disk` 为仅本次运行有效的 `ramfs`。 [MXFS 磁盘格式与使用](MXFS.md#创建格式化和探测)

常用命令：

| 命令 | 说明 |
|---|---|
| `make` | 构建带 initramfs 的内核 |
| `make run` | 启动 RISC-V QEMU，默认创建/复用 `build/mxfs.img` 并挂载到 `/disk` |
| `make mkfs.mxfs` | 单独构建宿主机格式化工具 `build/mkfs.mxfs` |
| `make fsck.mxfs` | 单独构建宿主机只读一致性检查工具 `build/fsck.mxfs` |
| `make run DISK=/path/to/data.img` | 接入指定的原始块设备镜像替代默认 `build/mxfs.img` |
| `make run DISK=` | 不挂数据盘，仅使用内存文件系统启动 |
| `make run NET=1` | 启用 QEMU 用户网络（`eth0`：`10.0.2.15/24`，网关 `10.0.2.2`） |
| `make run UDP_PORT=42001` | 启用网络，将宿主机 `127.0.0.1:42001` UDP 转发到 Minux 同端口 |
| `make run PCAP=build/eth0.pcap` | 启用网络并将 `eth0` 抓包写入指定 `pcap` 文件 |
| `make debug` | 启动并暂停 QEMU，等待 GDB 连接 `localhost:1234` |
| `make clean` | 清理 `build/` 构建产物 |

### x86-64

```sh
make ARCH=x86_64 run
```

构建 UEFI 引导器 `build-x86_64/BOOTX64.EFI`、内核 `build-x86_64/minux.elf` 和 FAT32 启动镜像 `build-x86_64/boot-fat32.img`，以只读虚拟 USB 方式在 QEMU `q35` + OVMF 下启动，COM1 串口接入当前终端。

实机串口使用 115200、8N1。用 macOS 串口工具验证 `cat init` 时，请关闭 XON/XOFF 软件流控。ELF 中含有 `0x13` 等控制字节，启用流控可能导致串口工具暂停发送按键。二进制数据也可能改变终端显示，建议用原始串口日志核对输出。

常用命令：

| 命令 | 说明 |
|---|---|
| `make ARCH=x86_64` | 仅构建引导器、内核与 FAT32 启动镜像 |
| `make ARCH=x86_64 run X86_QEMU_MEMORY=5G` | 指定 QEMU 内存大小（默认 `256M`） |
| `make ARCH=x86_64 run OVMF_DIR=/path/to/qemu` | 指定 OVMF 固件目录（或分别传 `OVMF_CODE` 与 `OVMF_VARS`） |
| `make ARCH=x86_64 clean` | 清理 x86-64 构建产物 |

## 调度时钟频率

两种架构共用编译期 `CONFIG_HZ` 配置，默认 100 Hz，对应 10 ms 的调度 tick 周期。配置值为 1 到 1000 之间的整数，单位为 Hz。以下命令将频率设为 250 Hz。

```sh
make CONFIG_HZ=250
make ARCH=x86_64 CONFIG_HZ=250
```

`run` 和 `test` 目标同样接受 `CONFIG_HZ`。每次构建根据传入的频率生成内核配置头，省略时采用默认值 100。切换频率会自动重编译内核，无需清理构建目录。 [进程与调度](SCHED.md#时钟抢占)

## 运行测试

### RISC-V

```sh
make test
```

依次运行构建检查、MXFS 格式和启动回归、内核自测、串口回归和 QEMU 用户网络测试。块设备测试使用独立的原始扇区镜像。串口回归使用 QEMU 的指令计数时钟验证亚毫秒定时等待。传入 `V=1` 可查看完整日志。

使用 `make test-fsck-mxfs` 在宿主机上单独运行 `fsck.mxfs` 合法与损坏镜像自动化测试；使用 `make test-mxfs` 运行包含 `test-fsck-mxfs` 在内的完整 MXFS 回归，覆盖格式化、探测、挂载、空间管理、inode、文件读写、目录、同步与关机故障注入，以及同一临时镜像上的多次冷启动与真实内核 `reboot` 持久化验证（每次 QEMU 退出后执行 `fsck.mxfs` 检查）。格式测试还会创建超过 512 MiB 的临时稀疏文件。正式内核 shell 和自测内核均只写入测试临时镜像，不使用开发者的 `DISK`。详见 [MXFS 回归验证](MXFS.md#回归验证)。

使用 `make test-network` 单独运行网络测试，可传入 `PCAP=build/eth0.pcap` 保存抓包。

### x86-64

```sh
make ARCH=x86_64 test
```

自动构建并冷启动正式镜像与 5 个自测镜像，通过 COM1 验证 shell、内存、缺页、时钟、调度和用户态功能。串口回归会逐字节核对 `cat init`（按 TTY 规则将 LF 转成 CRLF），并检查连续发送时的 Ctrl-C 和后续命令。正式镜像额外使用含 PCIe 桥、多功能设备和两张模拟网卡的拓扑启动一次，通过 QMP 对照 PCI 功能、桥拓扑和 BAR 地址。原始串口日志保存在 `build-x86_64/test-logs/<内存大小>/`，PCI 枚举日志为 `pci.log`。

串口回归还会执行 `reboot`，在新启动的 shell 中运行命令，再执行 `poweroff` 并确认 QEMU 正常退出。x86-64 关机需要可用的 PM1 控制寄存器和静态的根作用域 `\_S5` 包。内核只解析部分 AML，不执行固件方法。缺少支持时 `poweroff` 返回 `ENOTSUP`，等待固件进入 ACPI 模式超时则返回 `ETIMEDOUT`，两种情况下 shell 均可继续使用。

时钟和调度自测使用 QEMU 的指令计数时钟，使高频调度 tick 和亚毫秒定时等待的验证具有可重复性。

验证 4 GiB 以上高内存：

```sh
make ARCH=x86_64 test X86_QEMU_MEMORY=5G
```

如需单独启动某个自测镜像手动查看（支持传入 `X86_QEMU_MEMORY=5G`）：

- `make ARCH=x86_64 run-memory-test` 运行内存分配器、用户页表和 ACPI 关机自测
- `make ARCH=x86_64 run-fault-test`：高半区缺页异常诊断自测
- `make ARCH=x86_64 run-timer-test`：时钟中断自测
- `make ARCH=x86_64 run-sched-test`：内核线程与抢占调度自测
- `make ARCH=x86_64 run-user-test`：Ring 3 与用户态自测

## 在工控机上通过 U 盘启动

1. **构建启动文件**

   ```sh
   make ARCH=x86_64
   ```

   产物为 `build-x86_64/BOOTX64.EFI` 和 `build-x86_64/minux.elf`。

2. **制作启动 U 盘**

   准备一个 FAT32 格式的 U 盘，创建 `EFI/BOOT/` 目录并复制上述两个文件（内核文件名为大写）：

   - `build-x86_64/BOOTX64.EFI` → `EFI/BOOT/BOOTX64.EFI`
   - `build-x86_64/minux.elf` → `EFI/BOOT/MINUX.ELF`

   x86 启动接口已升级到 v2，更新 U 盘时请同时替换引导器和内核。要传入内核启动参数，可在同一目录创建 `MINUX.CFG`，例如：

   ```text
   minux.ip=192.168.77.2/24
   ```

3. **连接串口**

   用 RS-232 串口线将工控机板载 COM1（I/O `0x3f8`）接到宿主机，在宿主机打开串口终端。

4. **从 U 盘启动**

    ```sh
    lsblk -o PATH,TRAN,SIZE,FSTYPE,LABEL,MOUNTPOINTS
    sudo efibootmgr -v
    sudo efibootmgr --bootnext XXXX && sudo systemctl reboot
    ```
