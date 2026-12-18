# Minux v4.6 验收基线

2026-12-17，基于提交 `11c25ea` 的 v4.6 工作区实现，在新建的独立构建目录完成 x86-64 构建。QEMU 256 MiB 和 5 GiB 两档共十二次冷启动全部通过，RISC-V 双盘全量回归通过。2026-12-18，G31XC-N100 完成 v4.2–v4.6 实机联合验收。 [实机联合验收](#实机联合验收)

宿主为 macOS 15.7.4 arm64，工具链为 Apple Clang 17.0.0、Zig 0.15.2、mtools 4.0.50、GNU Make 3.81、Python 3.9.6、QEMU 11.1.3 及配套 OVMF。x86-64 使用单 CPU 的 `q35`、TCG 和只读 FAT32 虚拟 U 盘，每次复制新的 OVMF 变量文件。

## x86-64 QEMU 验收

| 镜像 | 256 MiB | 5 GiB |
|---|---|---|
| 正式 shell | COM1 输入、命令、管道、重定向、Ctrl-C 通过 | 相同用例通过 |
| 内存 | 119/119 项通过，含 COW 页表复制及失败回滚 | 119/119 项通过，含 4 GiB 以上 RAM 块读写 |
| 缺页 | 向量 `0x0e`，错误码 `0x02`，RIP 与 CR2 匹配预期 | 同左 |
| 时钟 | 11 tick，10 个间隔累计 1,002.848 ms | 11 tick，10 个间隔累计 1,001.644 ms |
| 调度 | 102 项通过，空闲页 `51877->51877` | 102 项通过，空闲页 `1287333->1287333` |
| 用户态 | 288 项检查通过，空闲页 `51807->51807` | 288 项检查通过，空闲页 `1287263->1287263` |

内存自测分别通过 memblock 15/15、buddy 18/18、slab 49/49、x86 用户页表 37/37。用户页表自测覆盖部分复制失败后父页表写权限与引用计数保持正确、只读页共享、子页表释放及再次复制。5 GiB 档验证了 `0x1bfc00000` 起始的 order-10 RAM 块。

用户态自测保留 v4.5 的 Ring 3 抢占、缺页、异常隔离和静态 C ELF 用例，新增以下检查。

- `fork`、`clone` 与 COW，包括用户写入、内核经管道 `read` 写入共享用户页、匿名映射解除和堆分配。无效返回 RIP、非规范 RSP 均以 SIGSEGV 回收，避免遗留子进程。
- 144 字节 x86-64 `stat`、32 字节原始 `sigaction`、进程组继承、查询与前台交接。
- 信号打断管道读写和定时等待、临时信号掩码、`wait4` 及执行新 ELF。
- 原有 `/test/mmap`、`/test/signals`、`/test/time`、`/test/poll`、`/test/libc` 均在 x86-64 上退出为 0。私有测试根文件系统卸载后，页帧与 slab 活跃对象计数回到基线。

正式镜像的内置 initramfs 带有 23 个静态命令。两档内存的 QEMU COM1 均使用 IRQ 4、GSI 4、I/O APIC pin 4 和向量 `0x24`。自动串口脚本验证以下交互。

- `ls /`、`cd`、`pwd`、`ls -l`、`mkdir`、`cp`、`mv`、`rm`、`grep | head`、`>` 与 `>>`。
- 5152 字节跨管道容量的多级传输，`wc -l` 得到 32，Minux 与宿主机 `cksum` 均得到 `3454844897 5152`。
- 换行前的阻塞、回显和退格修正。运行 `cat | cat` 后输入 `tty-ready`，同时收到 TTY 回显与管道输出。Ctrl-C 使两个成员以 SIGINT 退出，`ps` 确认已经回收，shell 继续接受命令。
- `free`、`uptime`、`ps` 和 `ping -c 1 127.0.0.1`，验证内存根文件系统中的 `/proc` 和回环 ICMP。

256 MiB 串口日志节选（省略终端光标控制序列和中间用例）。

```text
Minux: COM1 IRQ 4 -> GSI 4, I/O APIC pin 4, vector 0x24
user task 2: start /init
minux$ ls /
bin  dev  init  proc  tmp
minux$ echo ok | wc -l
1
minux$ cat | cat
tty-ready
tty-ready
^C
user task 34: signal 2
user task 35: signal 2
minux$ echo recovered
recovered
minux$
```

## RISC-V 回归

用 riscv64-elf-gcc 16.2.0 在 `build/v4.6` 构建并执行完整 `make test all`，退出状态为 0。双盘内核各通过 44 组共 1440 项检查，磁盘子进程分别返回 42 和 73。串口和 shell、文件工具、回环及 QEMU 用户网络 ICMP/UDP、宿主机端口转发、抓包、ext2 重启与 `e2fsck -fn`（退出状态 0）均通过。构建选择的 12 项独立检查全部通过。

## 启动文件与日志

验收产物保存在 `build-x86_64/baseline-v4.6/`。六张 FAT32 镜像中的 EFI 引导器、内核 ELF 均与原始构建文件逐字节一致，内核 ELF 没有重定位项。

```text
437284db54a05827431c86f29ebd7b4ea6e06ceebe5432ccc62c47a7169eaf23  BOOTX64.EFI
8627412c245229a2a84e6f88b01c84daef5f721e883cb79cc53f79fbd2d7995f  minux.elf
cbb60ec52b26ca9c624e59d171df7d5b604cac04a620bcaaeb833a66bc8af487  boot-fat32.img
0864f5f7c112bede49f6f2c87a3fc3f2bd7b35ea7f032696762a6fdd2a6d189f  user-test/minux.elf
```

目录中还保留五个独立自测镜像、`x86-256M-build-test.log`、`x86-5G-test.log`、`riscv-make-test.log`，以及两档内存的十二份原始 COM1 日志（`test-logs/256M/`、`test-logs/5G/`）。

```sh
cd build-x86_64/baseline-v4.6
shasum -a 256 -c SHA256SUMS
shasum -a 256 -c COM1-SHA256SUMS
```

## 复现

在包含 v4.6 实现的工作区使用新的构建目录执行如下命令。

```sh
make -j4 ARCH=x86_64 ARCH_BUILD_DIR=build-x86_64/v4.6-check test
make ARCH=x86_64 ARCH_BUILD_DIR=build-x86_64/v4.6-check X86_QEMU_MEMORY=5G test
make -j4 ARCH=riscv ARCH_BUILD_DIR=build/v4.6-check test all
```

实机每次启动前将通过 QEMU 回归的 EFI 和对应 ELF 复制到 U 盘的 `EFI/BOOT/BOOTX64.EFI` 和 `EFI/BOOT/MINUX.ELF`，核对 SHA-256。分别冷启动五张独立自测镜像，再使用正式镜像从 Mac 的 115200 波特、8N1 串口终端复跑 shell 用例。 [实机启动步骤](BUILD.md#从工控机的-u-盘启动)

## 实机联合验收

2026-12-18，在 G31XC-N100 上先启动 [v4.2 固定基线](BASELINE-v4.2.md#实机冷启动)，确认 UEFI 交接和 COM1。v4.3–v4.6 的联合验收使用最新提交 `421318ca59917a08b4f0e5815aca0f7355a9772c` 的累积实现，从新的构建目录 `build-x86_64/hardware-20261218/head/` 构建。六张镜像在 QEMU 256 MiB 与 5 GiB 两档均通过回归，并逐一核对从 FAT32 镜像提取的 EFI 和 ELF。该提交的 RISC-V 全量回归也通过。

主板标识 `NUC32R`，BIOS 版本 5.27。Ubuntu 确认 COM1 为 16550A、I/O `0x3f8`、IRQ 4，四颗 Intel I226-V（`8086:125c`，rev 04）分别位于 `01:00.0` 至 `04:00.0`。`ubuntu-154752.log` 还留存了四个网口对应的 MAC 地址。工控机内存自测发现了 4 GiB 以上的 RAM 区间，ACPI 枚举得到 LAPIC `0xfee00000`、HPET `0xfed00000`，HPET 周期 52,083,333 fs。

| 里程碑 | 镜像 | 实机结果 | COM1 原始日志 |
|---|---|---|---|
| v4.3 | 内存 | 高半区页表 8/8、memblock 15/15、buddy 20/20、slab 49/49、用户页表 59/59，合计 151 项；在 `0x27f800000` 读写 order-10 RAM 块 | `memory-test-160915.log` |
| v4.3 | 缺页 | 向量 `0x0e`、错误码 `0x02`，RIP `0xffff8000691f6810`，CR2 `0x691d7000`，均与自测预期一致 | `fault-test-161244.log` |
| v4.4 | 时钟 | LAPIC 校准为 2,399,997 Hz（分频 16），11 个 tick 的 10 个间隔累计 999,999,837 ns，单次间隔 99,998,853–100,001,926 ns，554,360 次单调时间读取通过 | `timer-test-161555.log` |
| v4.4 | 调度 | 102 项通过，10 ms 与 40 ms 唤醒分别耗时 10,011,406 ns、40,011,562 ns；两个忙跑线程跨 2 个 tick 抢占，忙跑期间到期线程在 40,010,833 ns 恢复；空闲页 `1991274->1991274` | `sched-test-161848.log` |
| v4.5 | 用户态 | 297 项通过；Ring 3 抢占、异常隔离、系统调用和回收、静态 C ELF、libc、COW、信号、定时等待和多路复用；空闲页 `1991204->1991204` | `user-test-162142.log` |
| v4.6 | 正式 shell | COM1 IRQ 4、GSI 4、I/O APIC pin 4、向量 `0x24`；命令、文件操作、多级管道及 5152 字节传输、回显、退格、阻塞输入、Ctrl-C 和进程回收、`free`/`uptime`/`ps`、回环 ICMP 全部通过 | `shell-162526.log` |

正式镜像通过 Mac 串口复跑 QEMU 的完整 shell 用例。长管道的 `wc -l` 为 32，`cksum` 为 `3454844897 5152`。Ctrl-C 使两个前台 `cat` 进程以 SIGINT 退出，`ps` 确认已回收，`echo recovered` 正常返回。回环 `ping` 收到 1/1 个应答。验收结束后 KINGSTON 保留正式启动文件，工控机停留在 `minux$`。

本轮正式启动文件的 SHA-256 为：

```text
437284db54a05827431c86f29ebd7b4ea6e06ceebe5432ccc62c47a7169eaf23  BOOTX64.EFI
bf6fe91205ffb4b0ea95a8eb8de1f0e4860ffa17996651b8dc052a073e5f7f36  minux.elf
```

原始 COM1 日志、QEMU `head/test-logs/`、RISC-V 回归日志及每次复制到 KINGSTON 的 EFI/ELF 校验值均保存在 `build-x86_64/hardware-20261218/`。该目录的 `COM1-SHA256SUMS` 可用于核对原始实机日志，`head/SHA256SUMS` 记录六张镜像和启动文件的校验值。
