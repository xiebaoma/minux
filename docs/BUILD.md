# 构建与运行

Minux 支持 RISC-V（默认）和 x86-64 两种架构，均内置带 shell 的 initramfs。在 QEMU 中看到 `minux$` 提示符即可交互，按 `Ctrl+A` 再按 `x` 退出。

## 依赖环境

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

依次运行构建检查、串口与双盘回归、QEMU 用户网络测试及 ext2 重启持久化测试。串口回归使用 QEMU 的指令计数时钟验证亚毫秒定时等待。传入 `V=1` 可查看完整日志。

也可单独运行子测试：

```sh
make test-network            # 仅运行网络测试（可传 PCAP=... 保存抓包）
make test-ext2-persistence   # 仅运行 ext2 写入与重启持久化测试
```

持久化测试还会让 shell 脚本删除自身和当前工作目录，在仍持有引用时分别执行 `reboot` 和 `poweroff`。每轮结束后，宿主机用 `e2fsck -fn` 检查临时磁盘副本。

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

### I226-V 实机收发自测

构建独立的实机测试镜像。

```sh
make ARCH=x86_64 igc-test
```

FAT32 镜像为 `build-x86_64/igc-test/boot-fat32.img`。沿用下文的 U 盘启动方式时，将 `build-x86_64/BOOTX64.EFI` 和 `build-x86_64/igc-test/minux.elf` 放到 U 盘的 `EFI/BOOT/BOOTX64.EFI` 和 `EFI/BOOT/MINUX.ELF`。使用支持直接 DMA 的固件配置，将 Mac 与启动日志选中的 I226-V 网口用网线直连。

在 Mac 上打开 COM1 串口日志（115200，8N1），启用日志保存。在另一个终端进入仓库目录，使用接入网线的 Ethernet 接口启动测试脚本，然后从测试 U 盘启动工控机。例如，G31XC-N100 上次验收使用的 Mac 接口为 `en5`，首张 I226-V 的 MAC 为 `00:e0:b4:70:a2:59`。

```sh
sudo python3 -B tools/igc_test.py --interface en5 --target-mac 00:e0:b4:70:a2:59
```

脚本通过 macOS 系统 libpcap 收发原始以太网帧，并自动启动、停止 `tcpdump`。使用实验 EtherType `0x88b5`，可直接通过二层通信。 [IEEE 802 EtherType 注册表](https://www.iana.org/assignments/ieee-802-numbers)

`--target-mac` 可省略，此时脚本通过 Minux 的广播帧发现网卡。默认 PCAP 保存到 `build-x86_64/test-logs/g31xc-n100/` 下带时间戳的文件，也可通过 `--pcap <文件名>` 指定新文件。

一次启动依次执行以下检查。

| 阶段 | 检查内容 |
|---|---|
| 初始化 | MAC 复位完成后校验 PCI Bus Master、MAC、收发环、中断屏蔽和链路 |
| 单帧 | Minux 发送 42 字节并补零至 60 字节，Mac 回送 1514 字节帧，两端逐字节核对 |
| 连续收发 | 每批 32 帧，双向各 512 帧，覆盖 60 至 1514 字节和多次环回绕 |
| 队列满 | 每轮提交 63 帧并验证下一次提交返回 `-EAGAIN`，回收后重新提交。共 4 轮，每轮 Mac 核对 64 帧并发送 32 帧 |
| 断链恢复 | 等待串口提示 `UNPLUG` 后拔掉网线。串口确认 `-ENETDOWN`、完成回收并显示 `RECONNECT` 后插回。两端重新握手并验证收发 |

断链阶段仅拔掉网线（建议拔工控机一端的 RJ45 插头），保持 Mac 上的 USB Ethernet 转接器本身连接，按串口提示操作。拔线超时为 60 秒，重新插线超时为 90 秒。若断链时存在尚未完成的 TX，串口日志会记录 `aborted` 和 `resets`。已完成的 TX 正常回收。

串口出现 `Minux: x86 igc selftest passed` 且 Mac 出现 `Mac igc selftest passed` 表示本次测试通过。Mac 脚本还会核对保存的 PCAP 是否包含双向控制帧和数据帧。若失败，串口记录阶段、错误、控制寄存器、收发环游标以及描述符内容。保存串口日志和脚本产生的 PCAP 供实机验收。脚本通过非零退出码报告失败，PCAP 会保留。

### x86-64 实机 IPv4/ICMP/UDP 验收

使用正式镜像（`make ARCH=x86_64`）和 U 盘上的 `EFI/BOOT/MINUX.CFG`（写入 `minux.ip=192.168.77.2/24`）进行单次启动验收。将工控机 COM1 与 `0000:01:00.0` 网口直连到 Mac，在 Mac 上运行验收脚本后再启动工控机：

```sh
sudo python3 -B tools/net_test.py \
    --serial /dev/cu.usbserial-10 \
    --interface en5 \
    --target-mac 00:e0:b4:70:a2:59
```

脚本自动记录原始 COM1 串口日志（`serial.log`）、`tcpdump` 抓包（`eth0.pcap`）和逐项报告（`report.txt`），默认保存在 `build-x86_64/test-logs/g31xc-n100/net-<时间戳>/`（可用 `--log-dir` 指定目录）。按顺序执行：

1. 启动并核对串口 `eth0` MAC、静态 IPv4 配置和链路状态，完成 `127.0.0.1` 回环 `ping` 与 `udpcat`（0、17、1472 字节、超长拒绝、超时和端口重绑）。
2. 在 Mac 未配置 `192.168.77.1` 时由 Minux 发起访问验证 ARP 1 秒超时，再配置 `192.168.77.1/24` 验证重新发起 ARP 解析与通信。
3. 执行双向 `ping` 与双向 `udpcat`（0、17、1472 字节经 `/tmp` 往返逐字节核对及 1473 字节超长拒绝）。
4. 按提示拔插一次网线，确认串口记录 `link=down`、`link=up` 和收发/丢包/复位计数，恢复后复测双向 ICMP 和 UDP，最后 `poweroff` 并核对 PCAP 中的 ARP、ICMP 与 UDP 报文。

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

   x86 启动接口已升级到 v2，更新 U 盘时请同时替换引导器和内核。要传入内核启动参数，可在同一目录创建 `MINUX.CFG`，例如：

   ```text
   minux.ip=192.168.77.2/24
   ```

   文件使用 ASCII 纯文本，最多 255 字节（含换行）。参数由空格、制表符或换行分隔。缺少文件时使用空命令行。文件过长、含非法字符或读取失败时，引导器提示并忽略整个文件。串口日志中的 `hwinfo: cmdline` 显示传给内核的参数。

3. **连接串口**

   用 RS-232 串口线将工控机板载 COM1（I/O `0x3f8`）接到宿主机，在宿主机打开串口终端。

4. **从 U 盘启动**

   打开固件的一次性启动菜单，选择 U 盘对应的 UEFI 启动项。在 COM1 看到 `minux$` 后，执行 `ls /` 和 `ping -c 1 127.0.0.1`。若能看到固件输出却没有内核日志，请核对 FAT32 分区内的两个文件名，并确认它们来自同一版本。

   如果已在 Ubuntu 中注册 U 盘启动项，可以先查看启动顺序，再把下方的 `XXXX` 替换成该项的四位十六进制编号。

    ```sh
    lsblk -o PATH,TRAN,SIZE,FSTYPE,LABEL,MOUNTPOINTS
    sudo efibootmgr -v
    sudo efibootmgr --bootnext XXXX && sudo systemctl reboot
    ```

   [v5.0 发布基线](BASELINE-v5.0.md) 包含预编译启动文件、双架构回归结果和直连网络配置。
