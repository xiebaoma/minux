# 构建与运行

本文档说明在 macOS / Linux 与 Windows x64 宿主机上构建、运行和调试 Minux 的方法。

`make` 默认构建 RISC-V 内核，`make ARCH=x86_64` 构建 x86-64 内核及 UEFI 启动镜像。两种内核均包含用户态支持和带有 shell 的内置 initramfs，可通过对应的 `run` 目标启动。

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

## macOS 构建与启动 x86-64

| 用途 | 工具与实测版本 |
|---|---|
| 编译 | Apple Clang 17.0.0 |
| 链接 | Zig 0.15.2 的 `zig lld-link` 和 `zig ld.lld`，LLD 20.1.2 |
| 制盘 | mtools 4.0.50 提供的 `mformat`、`mmd` 和 `mcopy` |
| 启动 | `qemu-system-x86_64` 11.1.3 与附带的 OVMF |
| 构建入口 | GNU Make 3.81 |

这些命令需要在终端的 `PATH` 中。mtools 可用 `brew install mtools` 安装，`mdir` 也由它提供。使用独立的 LLD 时可传 `UEFI_LD=lld-link X86_LD=ld.lld`。编译器可分别通过 `UEFI_CC` 和 `X86_CC` 指定。 [Zig 0.15.2 Apple Silicon 下载](https://ziglang.org/download/0.15.2/zig-aarch64-macos-0.15.2.tar.xz)

### 制作启动镜像

```sh
make ARCH=x86_64
file build-x86_64/BOOTX64.EFI build-x86_64/minux.elf
mdir -i build-x86_64/boot-fat32.img ::/EFI/BOOT
make ARCH=x86_64 run
```

`all` 将 EFI 引导器和内核放到 64 MiB FAT32 镜像的 `EFI/BOOT/BOOTX64.EFI` 和 `EFI/BOOT/MINUX.ELF`。`run` 将镜像作为只读虚拟 USB 挂到 QEMU `q35`，每次使用新复制的 OVMF 变量文件。内核经 COM1 报告四级页表和 UEFI 内存图。ACPI 探测通过时，`Minux: ACPI APIC ID=` 一行会显示 APIC ID、LAPIC 和 HPET 的物理地址，以及从 HPET 读出的计数周期。初始化内存、内置 initramfs、定时器和 COM1 接收中断后，静态 C `/init` 执行 `/bin/sh`，串口出现 `minux$ `。此时可以执行 `ls`、`echo ok | wc -l` 和文件重定向，`/tmp` 中的文件在本次启动期间保存在内存中。按 Ctrl-A 再按 `x` 退出 QEMU。

默认从 `/opt/homebrew/share/qemu` 读取 `edk2-x86_64-code.fd` 和 `edk2-i386-vars.fd`。可用 `OVMF_DIR` 指定目录，或通过 `OVMF_CODE` 和 `OVMF_VARS` 指定成对的固件与变量模板。

### 从工控机的 U 盘启动

1. 用 `make ARCH=x86_64 probe` 构建独立的 v4.1 探针。将 `build-x86_64/probe/BOOTX64.EFI` 复制到 FAT32 U 盘的 `EFI/BOOT/BOOTX64.EFI`，从工控机的一次性启动菜单选择该 U 盘的 UEFI 项。记录显示器上出现的 `Minux v4.1 UEFI probe` 和 BIOS 版本。 [v4.1 验收记录](BASELINE-v4.1.md)
2. 在 Ubuntu 核对板载 COM1 的 I/O 地址和 IRQ，用 RS-232 接到 Mac 并验证 Ubuntu 能发出测试行。Minux 早期控制台使用 I/O `0x3f8`、115200 波特、8N1、无流控。
3. 用 `build-x86_64/BOOTX64.EFI` 替换 U 盘的 `EFI/BOOT/BOOTX64.EFI`，把 `build-x86_64/minux.elf` 同时复制为 `EFI/BOOT/MINUX.ELF`。这些是放进 QEMU 镜像的同一对文件。当前 EFI 文件未签名，固件须允许加载才能启动。
4. 打开 Mac 串口终端，再从 U 盘冷启动。保留显示器上的引导阶段、Mac 收到的内核入口及内存图日志以及 COM1 中断路由。
5. 运行 `ls /`、`echo ok | wc -l`、`echo minux > /tmp/note` 和 `cat /tmp/note`。启动 `cat | cat` 后输入一行文字，再按 Ctrl-C，核对两个进程的 SIGINT 日志和重新出现的 `minux$ `。执行 `echo recovered` 验证后续交互。验收结束后拔掉 U 盘并重启回 Ubuntu。

验收 v4.2 时使用该版本固定的 EFI 和 ELF，并按验收基线核对 SHA-256。 [v4.2 验收基线](BASELINE-v4.2.md#启动文件)

### 在镜像副本中替换 EFI 文件

构建默认镜像并退出 QEMU 后，在仓库根目录执行以下命令。将 `./candidate.efi` 换成要验证的 x86-64 EFI 应用路径。

```sh
cp build-x86_64/boot-fat32.img build-x86_64/boot-dev-fat32.img
mcopy -o -i build-x86_64/boot-dev-fat32.img \
    ./candidate.efi ::/EFI/BOOT/BOOTX64.EFI
mdir -i build-x86_64/boot-dev-fat32.img ::/EFI/BOOT
make ARCH=x86_64 run UEFI_IMAGE=build-x86_64/boot-dev-fat32.img
```

### 调试 QEMU 启动

可用 `tee` 记录控制台会话。退出 QEMU 后再搜索内核输出。

```sh
make ARCH=x86_64 run 2>&1 | tee build-x86_64/ovmf.log
grep -aF 'Minux v4.3 x86-64 kernel entered' build-x86_64/ovmf.log
```

`X86_QEMU_MEMORY` 默认为 `256M`。用 `make ARCH=x86_64 run X86_QEMU_MEMORY=5G` 验证 4 GiB 以上的内存区间。串口的 `memblock RAM` 显示未标为运行时的 UEFI 常规 RAM，`memblock reserved` 显示保留区，`memblock free` 显示扣除保留区后的完整页。各区间使用左闭右开的物理地址。EFI Loader、Boot Services、运行时、ACPI 和 MMIO 区在早期启动阶段保留，UEFI 内存图的空洞排除在可用 RAM 之外。 [UEFI 内存类型](https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html#memory-type-usage-after-exitbootservices)

运行期间按 Ctrl-A 再按 `c` 切到 `(qemu)` 监控器。`info block` 查看镜像路径及只读状态，`info registers` 查看寄存器。再按 Ctrl-A、`c` 返回固件控制台。 [QEMU 终端快捷键](https://www.qemu.org/docs/master/system/mux-chardev.html) · [QEMU 监控器命令](https://www.qemu.org/docs/master/system/monitor.html)

可用 `QEMU` 附加日志参数。`guest_errors` 日志只记录对应事件，固件控制台输出仍可用 `tee` 记录。 [QEMU 命令行选项](https://www.qemu.org/docs/master/system/invocation.html)

```sh
make ARCH=x86_64 run QEMU='qemu-system-x86_64 -d guest_errors -D build-x86_64/qemu.log'
```

### 内核页表

内核用 ELF `.bss` 中的 2 MiB 工作区建表，UEFI 引导器在交接时已映射这段内存。新页表临时保留内核装载地址、启动栈与交接数据、UEFI 内存图的恒等映射，并将这些区域映射到 `0xffff800000000000 + PA`。切换 CR3 后，内核跳转到高半区，在高地址栈上重载 GDT、IDT 和 TSS，清空低半区根项并刷新 TLB。内核代码和数据在高半区线性映射中运行。线性映射还覆盖 `memblock free` 区间，空闲 RAM 可读写且不可执行，使用对齐的 2 MiB 大页和边界处的 4 KiB 页。进入高半区后，内核按需以 4 KiB 页只读映射 RSDP 和用到的 ACPI 表，再用不可缓存、可读写的 4 KiB 页映射 LAPIC、HPET 和 I/O APIC。表页和设备页均不可执行。

| 内核段 | 启动阶段的恒等映射 | 高半区线性映射 |
|---|---|---|
| `.text` | 只读、可执行 | 只读、可执行 |
| `.rodata` | 只读、不可执行 | 只读、不可执行 |
| `.data`、`.bss` | 可读写、不可执行 | 可读写、不可执行 |

`Minux: x86-64 high-half paging enabled` 表示低半区恒等映射已撤销。`Minux: kernel paging CR3=` 同时打印内核和引导器的物理页表根。该启动路径要求支持 NX 的 CPU 和四级分页的固件交接。 [Intel 分页与权限说明](https://cdrdv2-public.intel.com/835754/253668-sdm-vol-3a.pdf#page=109)

### 内存分配器与用户页表自测

在仓库根目录运行。独立自测镜像位于 `build-x86_64/memory-test/boot-fat32.img`。

```sh
make ARCH=x86_64 run-memory-test
make ARCH=x86_64 run-memory-test X86_QEMU_MEMORY=5G
```

内核切换页表后，buddy 先从 `memblock` 保留页描述符，再接管其余空闲页。自测检查内核执行位置、启动栈、描述符表和系统调用入口的高地址映射，低半区根项以及内核段权限。自测复用 `memblock`、buddy 和 slab 套件，检查可用区间、页地址转换、各阶空闲块以及 `kmalloc/kfree` 的回收。默认 256 MiB 档通过耗尽并归还所有可用页验证拆分与合并。5 GiB 档从 buddy 取得 4 GiB 以上的块，写入并读回，再核对归还后的计数。自测期间本地中断保持关闭。

用户页表共享高半区内核映射，并各自拥有完整的低半区，用户可用地址为 `[0x0000000000001000, 0x0000800000000000)`。用户 ELF 从 `0x10000` 链接，最低 4 KiB 保留为空指针保护页。自测在 Ring 0 切换两个根表，经同一虚拟地址读写不同的物理页。测试还检查有效页权限、跨 PML4 槽解除映射与重映射、跨槽 COW 复制失败回滚，以及整个用户半区的数据页和页表页的回收。

看到 `Minux: x86 memory selftest passed` 后，按 Ctrl-A 再按 `x` 退出 QEMU。5 GiB 档还应打印 `Minux: buddy high RAM read/write phys=...`。

### 缺页诊断自测

普通 x86-64 内核加载自己的 GDT 和 CPU 异常向量 0–31 的 IDT，使用当前启动栈输出异常现场后停机。以下命令构建并启动独立的 `build-x86_64/fault-test/boot-fat32.img`。

```sh
make ARCH=x86_64 fault-test
make ARCH=x86_64 run-fault-test 2>&1 | tee build-x86_64/fault-test/com1.log
```

自测进入高半区后打印预期的 `RIP` 和 `CR2`，再向内核镜像此前的低地址恒等映射写入。COM1 应报告向量 `0x0e` 和错误码 `0x02`，表示内核态写入一个不在页表中的页。异常行的 `RIP` 应等于测试写指令的高半区运行时地址，`CR2` 应等于内核镜像的物理装载地址。按 Ctrl-A 再按 `x` 退出 QEMU。 [Intel 缺页错误码说明](https://cdrdv2-public.intel.com/835754/253668-sdm-vol-3a.pdf#page=244)

### 时钟中断自测

```sh
make ARCH=x86_64 run-timer-test
```

独立镜像位于 `build-x86_64/timer-test/boot-fat32.img`。内核用 HPET 校准 LAPIC 的单次定时器，以固定的 100 ms 节拍重装。自测在 IRQ 返回后观察连续 11 个 tick，校验 10 个间隔和 HPET 单调时间。看到 `Minux: x86 timer selftest passed` 后，按 Ctrl-A 再按 `x` 退出 QEMU。

### 内核线程与调度自测

```sh
make ARCH=x86_64 run-sched-test
make ARCH=x86_64 run-sched-test X86_QEMU_MEMORY=5G
```

独立镜像位于 `build-x86_64/sched-test/boot-fat32.img`。自测覆盖两个线程主动交替、普通等待的阻塞与按序唤醒、切换及 idle 返回后的 IF 状态，以及线程退出后栈页和任务描述符的回收。看到 `Minux: x86 scheduler selftest passed` 后，按 Ctrl-A 再按 `x` 退出 QEMU。 [调度与等待](SCHED.md#任务与就绪队列)

截止时间用例先让 40 ms 线程入队，再让 10 ms 线程入队。两者均阻塞后，由 LAPIC 中断唤醒 idle。自测检查 10 ms 线程先恢复、两个线程均达到各自截止时间，以及下一次调度 tick 仍按原来的节拍到达。COM1 的 `timer: idle wake elapsed_ns` 行记录实测时间。

抢占自测检查两个忙跑线程仅靠定时器 IRQ 轮流执行。另一组让忙跑线程和 40 ms 睡眠线程并存，检查睡眠线程能在下一个周期 tick 前获得 CPU。COM1 的 `preempt:` 行记录经过的 tick 数和睡眠线程恢复的时间。

### x86-64 Ring 3 自测

```sh
make ARCH=x86_64 run-user-test
make ARCH=x86_64 run-user-test X86_QEMU_MEMORY=5G
```

自测镜像位于 `build-x86_64/user-test/boot-fat32.img`。内核先验证 Ring 3 抢占、用户缺页与权限、异常退出、系统调用寄存器保存、未知调用及返回地址越界。随后启动自测专用的静态 C `/init` 与 `/test/c-probe`，检查初始栈、libc I/O、错误指针、跨页短读写及浮点异常隔离。v4.6 增加 `stat`、`sigaction`、`fork`、匿名映射、COW、进程组、信号、管道、定时等待、多路复用和 libc 的用户态回归，并在卸载私有测试 ramfs 后核对页帧及 slab 活跃对象计数。看到 `Minux: x86 user-mode selftest passed` 后，按 Ctrl-A 再按 `x` 退出 QEMU。 [x86-64 用户态异常入口](TRAP.md#x86-64-ring-3-与异常返回)

### x86-64 QEMU 全量回归

```sh
make ARCH=x86_64 test
make ARCH=x86_64 test X86_QEMU_MEMORY=5G
```

该目标依次冷启动正式镜像和五个独立自测镜像，全程使用 COM1 收发自动验证。正式镜像覆盖回显、退格、阻塞读、多级管道、重定向、目录与文件工具、Ctrl-C 后终端回收、`/proc` 命令以及回环 ICMP。原始串口日志保存在 `build-x86_64/test-logs/256M/` 和 `build-x86_64/test-logs/5G/`。 [v4.6 验收基线](BASELINE-v4.6.md)

## macOS / Linux 构建与启动

```bash
git clone --branch v4.0 https://github.com/xiebaoma/minux.git
cd minux
make run
```

`make run` 构建内核 `build/minux.elf`，默认创建并在后续启动时复用数据盘 `build/disk.ext2`。符合可写条件的 ext2 镜像挂载到 `/disk` 后，支持创建和变更普通文件与目录。 [文件系统与可写范围](FS.md)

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
| `make run UDP_PORT=42001` | 启用 QEMU 用户网络，将宿主机 `127.0.0.1:42001` 的 UDP 数据报转发到 Minux `10.0.2.15:42001` |
| `make run NET=1 PCAP=build/eth0.pcap` | 启用 QEMU 用户网络并将 `eth0` 原始以太网帧写入指定 `pcap` 文件（仅传 `PCAP=...` 也会自动启用网络） |
| `make debug` | 启动 QEMU 并暂停（`-s -S`），等待 GDB 连接 `localhost:1234`（同样支持 `NET=1`、`UDP_PORT=...` 与 `PCAP=...`） |
| `make dump` | 将内核反汇编输出到 `build/minux.asm` |
| `make test` | 在 `build/test/` 下运行双盘、串口、QEMU 用户网络和 ext2 重启回归，`V=1` 查看完整日志 |
| `make test-network` | 单独运行 QEMU 用户网络验收（传入 `PCAP=build/test/network.pcap` 可保留本次 `eth0` 抓包） |
| `make test-ext2-persistence` | 单独运行 ext2 写入及重启验收 |
| `make clean` | 清理 `build/` 目录（清理前请先备份需保留的 `build/disk.ext2`） |

`lo` 使用 `127.0.0.1`。在 Minux shell 中运行 `ping -c 1 127.0.0.1` 测回环，启用 `NET=1` 后可运行 `ping -c 2 -W 1 10.0.2.2` 测网关。`-c` 指定发包次数，省略时持续发送，按 Ctrl-C 返回 shell。`-W` 指定每包等待秒数，默认 1 秒。命令接受数字 IPv4 地址，以单调时钟计算 RTT。有限次数运行全部收到应答时返回 0，有超时返回 1，参数或系统错误返回 2。

`make test-network` 检查内核 ICMP Echo、shell 中 `ping` 和 `udpcat` 的收发、超时与 Ctrl-C，以及 UDP 双向收发、内存回收和 `eth0` 抓包。`udpcat` 测试还会把收到的数据经 `tee` 写入临时 ext2 镜像，重启后核对文件字节和 `cksum`。 [收发路径与抓包步骤](NET.md)

### 用 `udpcat` 和宿主机交换数据报

`udpcat IPv4 port` 从标准输入读到 EOF 后发送一个 UDP 数据报，负载可以是任意二进制数据，长度为 0 至 1472 字节。`udpcat -l [-W seconds] IPv4 port` 绑定本地地址和端口，收到一个数据报后原样写到标准输出并退出。端口范围为 1 至 65535，接收超时以正整数秒指定，省略 `-W` 会一直等待，可按 Ctrl-C 返回 shell。退出码 0 表示成功，1 表示接收超时，2 表示参数或 I/O 错误。

在宿主机执行 `make run UDP_PORT=42001` 后，用下面的命令在 Minux 中接收并保存数据报。

```sh
udpcat -l -W 30 10.0.2.15 42001 | tee /disk/udp-note | cksum
```

另开一个宿主机终端，发送数据报并计算原始负载的校验值。

```sh
python3 -c 'import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.sendto(b"minux udp\n", ("127.0.0.1", 42001))'
printf 'minux udp\n' | cksum
```

两端会得到相同的校验值和字节数。重启 Minux 后执行 `cat /disk/udp-note` 和 `cksum /disk/udp-note` 可检查持久化结果。

反向发送时，先在宿主机运行监听程序，绑定 `127.0.0.1:42002`。

```sh
python3 -c 'import socket, sys; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 42002)); s.settimeout(30); sys.stdout.buffer.write(s.recvfrom(1472)[0])'
```

在 Minux 中将同一文件发到宿主机网关地址。

```sh
udpcat 10.0.2.2 42002 < /disk/udp-note
```

发布验收可使用空的 `ARCH_BUILD_DIR`。例如，`make test all ARCH_BUILD_DIR=build/release-check PCAP=build/release-check/network.pcap V=1` 在单独目录构建自测和正式镜像，磁盘回归使用测试镜像副本。 [v4.0 发布基线与复现步骤](BASELINE-v4.0.md)

### 在 CLion 中调试内核

以 Makefile 项目打开仓库。在工具栏选中 **Minux QEMU (Debug Server)**，点 **Run**。也可以在项目终端运行 `make -f tools/clion-debug.mk debug`。QEMU 会暂停并在 `127.0.0.1:1234` 等待连接，串口输出和 Minux shell 都在启动它的终端里。

在 `init/main.c` 的 `start_kernel()` 内打断点，选中 **Minux Kernel Debug**。在 CLion 2026.3 的工具栏上选择 **Minux RISC-V GDB**，再点 **Debug**。连接刚建立时，CPU 可能停在固件入口，点 **Resume** 可运行到内核断点。结束后在 QEMU 终端按 Ctrl-A 再按 `x` 退出。

调试配置读取用 `-g -Og` 构建的 `build/debug/minux.elf`，默认挂载 `build/debug/disk.ext2`。

调试 ICMP 时，可以在 `net/icmp.c` 的 `ping_send()` 中对 `set_checksum(icmp, len)` 这一行打断点，然后在 Minux shell 执行 `ping -c 1 127.0.0.1`。停住后可在 **Threads & Variables** 里查看调用栈和 `icmp`、`len` 等变量。

#### 调试用户态程序

在宿主机的项目目录生成目标程序的调试 ELF。例如，`make -f tools/clion-debug.mk user-symbols PROGRAM=cat` 生成 `build/debug/symbols/bin/cat`。省略 `PROGRAM` 会为所有自带命令生成符号，也会生成 `/init` 对应的 `build/debug/symbols/init.elf` 和 `/disk/bin/child` 对应的 `build/debug/symbols/child.elf`。符号文件须来自当前 QEMU 启动镜像所用的同一套构建产物。

等 Minux 显示 `minux$`，暂停 CPU，在 CLion 的 **Debug → GDB** 标签页运行 `add-symbol-file /项目绝对路径/build/debug/symbols/bin/cat`，并在 `user/cat.c` 中打断点。恢复运行后，在 Minux shell 执行 `cat /proc/uptime`。每个新的 GDB 会话都要重新加载目标程序的符号。切换程序前，禁用上一程序的断点，并用 `remove-symbol-file` 加上符号文件的绝对路径卸载它。

各用户程序复用同一段虚拟地址。要避免其他进程误触发断点，可先禁用用户态断点，用下面的 GDB 命令在 `cat` 的页表生效后停住。设置断点后恢复运行，再从 Minux shell 启动 `cat`。

```gdb
tbreak kernel/exec.c:208 if $_streq('kernel/sched.c'::current_task->comm, "cat")
```

停住后加载 `cat` 的符号，用 `satp` 寄存器的值将源码断点限制到该次启动的地址空间，再恢复运行。

```gdb
set $program_satp = $satp
tbreak user/cat.c:main if $satp == $program_satp
```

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
