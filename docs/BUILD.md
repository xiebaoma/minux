# 构建与运行

Minux 支持 RISC-V（默认）和 x86-64 两种架构，均内置带 shell 的 initramfs。在 QEMU 中看到 `minux$` 提示符即可交互，按 `Ctrl+A` 再按 `x` 退出。

## 依赖环境

建议直接让 AI 搞定

通用工具：GNU Make、`cpio`（支持 `-o -H newc`）、Python 3。

- **RISC-V**：RISC-V 交叉编译工具链、`qemu-system-riscv64`、`e2fsprogs`
- **x86-64**：`clang`、`zig`（使用 `zig lld-link`、`zig ld.lld`、`zig ar`；也可通过 `UEFI_LD` / `X86_LD` / `X86_AR` 指定独立工具）、`mtools`、`qemu-system-x86_64` 及 OVMF 固件

## 在 QEMU 上启动

### RISC-V（默认）

```sh
make run
```

构建 `build/minux.elf`，并在首次启动时创建持久化 ext2 数据盘 `build/disk.ext2` 挂载到 `/disk`（后续启动自动复用）。

常用命令：

| 命令 | 说明 |
|---|---|
| `make` | 仅构建内核与默认数据盘 |
| `make run DISK=/path/to/data.ext2` | 挂载指定 ext2 镜像 |
| `make run DISK=` | 不挂数据盘，仅使用内存文件系统启动 |
| `make run NET=1` | 启用 QEMU 用户网络（`eth0`：`10.0.2.15/24`，网关 `10.0.2.2`） |
| `make run UDP_PORT=42001` | 启用网络，将宿主机 `127.0.0.1:42001` UDP 转发到 Minux 同端口 |
| `make run PCAP=build/eth0.pcap` | 启用网络并将 `eth0` 抓包写入指定 `pcap` 文件 |
| `make debug` | 启动并暂停 QEMU，等待 GDB 连接 `localhost:1234` |
| `make clean` | 清理 `build/` 目录（需保留 `build/disk.ext2` 请先备份） |

### x86-64

```sh
make ARCH=x86_64 run
```

构建 UEFI 引导器 `build-x86_64/BOOTX64.EFI`、内核 `build-x86_64/minux.elf` 和 FAT32 启动镜像 `build-x86_64/boot-fat32.img`，以只读虚拟 USB 方式在 QEMU `q35` + OVMF 下启动，COM1 串口接入当前终端。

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

依次运行构建检查、串口与双盘回归、QEMU 用户网络测试及 ext2 重启持久化测试。串口回归使用 QEMU 的指令计数时钟验证亚毫秒定时等待。传入 `V=1` 可查看完整日志。

也可单独运行子测试：

```sh
make test-network            # 仅运行网络测试（可传 PCAP=... 保存抓包）
make test-ext2-persistence   # 仅运行 ext2 写入与重启持久化测试
```

### x86-64

```sh
make ARCH=x86_64 test
```

自动构建并冷启动正式镜像与 5 个自测镜像，通过 COM1 验证 shell、内存、缺页、时钟、调度和用户态功能。正式镜像额外使用含 PCIe 桥、多功能设备和两张模拟网卡的拓扑启动一次，通过 QMP 对照 PCI 功能、桥拓扑和 BAR 地址。原始串口日志保存在 `build-x86_64/test-logs/<内存大小>/`，PCI 枚举日志为 `pci.log`。

时钟和调度自测使用 QEMU 的指令计数时钟，使高频调度 tick 和亚毫秒定时等待的验证具有可重复性。

验证 4 GiB 以上高内存：

```sh
make ARCH=x86_64 test X86_QEMU_MEMORY=5G
```

如需单独启动某个自测镜像手动查看（支持传入 `X86_QEMU_MEMORY=5G`）：

- `make ARCH=x86_64 run-memory-test`：内存分配器与用户页表自测
- `make ARCH=x86_64 run-fault-test`：高半区缺页异常诊断自测
- `make ARCH=x86_64 run-timer-test`：时钟中断自测
- `make ARCH=x86_64 run-sched-test`：内核线程与抢占调度自测
- `make ARCH=x86_64 run-user-test`：Ring 3 与用户态自测

## 在工控机上通过 U 盘启动

Minux x86-64 可通过 FAT32 U 盘在支持 UEFI 的工控机（如 G31XC-N100）上实机启动，并通过板载 COM1 串口操作 shell。整个系统运行在内存中，不会改动本地硬盘。

1. **构建启动文件**

   ```sh
   make ARCH=x86_64
   ```

   产物为 `build-x86_64/BOOTX64.EFI` 和 `build-x86_64/minux.elf`。

2. **制作启动 U 盘**

   准备一个 FAT32 格式的 U 盘，创建 `EFI/BOOT/` 目录并复制上述两个文件（内核文件名为大写）：

   - `build-x86_64/BOOTX64.EFI` → `EFI/BOOT/BOOTX64.EFI`
   - `build-x86_64/minux.elf` → `EFI/BOOT/MINUX.ELF`

3. **连接串口**

   用 RS-232 串口线将工控机板载 COM1（I/O `0x3f8`）接到宿主机，在宿主机打开串口终端。

4. **从 U 盘启动**

    自行上网查看 U 盘启动教程，我自己是在Ubuntu上通过命令行启动的

    ```sh
    lsblk -o PATH,TRAN,SIZE,FSTYPE,LABEL,MOUNTPOINTS
    sudo efibootmgr -v
    sudo efibootmgr --bootnext XXXX && sudo systemctl reboot
    ```
