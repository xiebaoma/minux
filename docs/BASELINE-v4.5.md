# Minux v4.5 验收基线

2026-12-16 从源码提交 `b9c72d5c2433a56fc9a123e43abd4ecea06efbde` 的归档在空目录构建。x86-64 的十二次单核 QEMU 冷启动（覆盖普通 `/init`、用户态自测、内存与用户页表、缺页诊断、时钟和调度）及 RISC-V `make ARCH=riscv test all` 全量回归全部通过。2026-12-18，G31XC-N100 通过当前累积实现的用户态自测。启动横幅沿用现有的 v4.2 引导器和 v4.3 内核标识，以下提交与校验值对应 QEMU 验收产物。 [v4.4 验收基线](BASELINE-v4.4.md)

## x86-64 QEMU 冷启动

宿主为 macOS 15.7.4 arm64，使用 GNU Make 3.81、Apple Clang 17.0.0（`clang-1700.0.13.5`）、Zig 0.15.2（LLD 20.1.2）、mtools 4.0.50 和 QEMU 11.1.3。每次用 `q35`、TCG、`-smp 1` 和 `-no-reboot` 启动，从只读虚拟 U 盘加载 64 MiB FAT32 镜像，并使用新的 OVMF 变量文件副本。验收根据 COM1 标记、QEMU 寄存器/中断跟踪与宿主机超时判定。 [构建说明](BUILD.md#macos-构建与启动-x86-64)

| 镜像 | 256 MiB | 5 GiB |
|---|---|---|
| 普通 `run` | 切到 `CR3=0x0db0a000`，52,121 个空闲页，启动静态 C `/init` 经 `/dev/console` 输出并回收后进入 idle | 切到 `CR3=0x7db0c000`，1,287,577 个空闲页，启动静态 C `/init` 经 `/dev/console` 输出并回收后进入 idle |
| 用户态 `run-user-test` | 4 组共 262 项检查通过，空闲页计数回到 `52,113->52,113` | 4 组共 262 项检查通过，空闲页计数回到 `1,287,569->1,287,569` |
| 内存 `run-memory-test` | 109/109 项通过，耗尽并归还后空闲计数恢复 | 109/109 项通过，`0x1bfc00000` 起的 order-10 块读写与归还通过 |
| 缺页 `run-fault-test` | `RIP=0x000000000db00420` | `RIP=0x000000007db02420` |
| 时钟 `run-timer-test` | 连续 11 个 tick，10 个间隔合计 1,002.178 ms，单次间隔 96.673–104.788 ms，2,769,922 次单调时间读取通过 | 连续 11 个 tick，10 个间隔合计 1,002.404 ms，单次间隔 96.078–104.268 ms，2,764,054 次单调时间读取通过 |
| 调度 `run-sched-test` | 90 项检查通过，空闲页计数回到 `52,119->52,119` | 90 项检查通过，空闲页计数回到 `1,287,575->1,287,575` |

普通镜像两档均在回收 `/init` 后进入 idle，QEMU 监控器寄存器状态为 `HLT=1`、`IF=1`。内存检查包括 memblock 15/15、buddy 18/18、slab 49/49 和 x86 用户页表 27/27。两档缺页均报告向量 `0x0e`、错误码 `0x02`、`CR2=0xffffc00000001000`，`RIP` 等于内核装载基址加 `x86_page_fault_probe` 偏移 `0xf420`，异常现场与 QEMU CPU 跟踪逐项一致。 [缺页诊断自测](BUILD.md#缺页诊断自测)

### 用户态、系统调用与故障隔离

`run-user-test` 独立镜像覆盖四组用户态自测，两档内存均通过 262 项检查且测试前后页帧与 slab 零泄漏：

1. **Ring 3 抢占**：两个忙跑用户态探针仅靠 LAPIC 时钟中断轮转并在各自内核栈恢复现场；两档 QEMU 跟踪均记录到 33 次 `CPL=3` 时钟中断。
2. **Ring 3 缺页与硬件异常**：验证合法匿名用户缺页补页重试，以及非法未映射读、写只读页、执行 NX 页、越界访问内核线性映射区、`#UD` 和 `#NM` 异常的隔离退出与资源回收。
3. **Linux x86-64 `syscall` 与退出回收**：验证未知系统调用返回 `-ENOSYS` 并保留调用方寄存器与标志、`exit(60)` 传递退出码（含 `42`）、非用户态返回地址拦截，以及 PID、内核栈和地址空间的回收。
4. **内置 initramfs 静态 C ELF、最小 libc I/O 与故障恢复**：加载静态 C `/init` 与 `/test/c-probe`，核对 `crt0`/`_exit`、`argc`/`argv`/`envp`/`environ`、16 字节栈对齐、`main` 返回值（`0` 与 `42`）、`read(0)` 读 `/test/input.txt`、`write(1)` 经 `/dev/console` 输出至 COM1、`ENOSYS`/`EBADF`/`EFAULT` 坏指针与跨页短读写，以及 5 轮交替触发未映射访存、写只读 `.rodata`、执行 NX `.bss`、x87 浮点与 SSE 异常后的故障回收与后续正常输出。两档 QEMU 跟踪均记录到 46 次 `CPL=3` 缺页与 6 次 `CPL=3` 浮点/SIMD 异常。 [x86-64 Ring 3 自测](BUILD.md#x86-64-ring-3-自测) · [系统调用与用户异常](TRAP.md#x86-64-ring-3-与异常返回)

### 定时唤醒与抢占回归

| 内存 | idle 中的 10 ms 等待 | idle 中的 40 ms 等待 | 下一个调度 tick | 忙跑期间的 40 ms 等待 |
|---|---:|---:|---:|---:|
| 256 MiB | 13.302 ms | 45.350 ms | 101.883 ms | 43.695 ms |
| 5 GiB | 13.266 ms | 42.548 ms | 103.700 ms | 41.193 ms |

两档 `run-sched-test` 的抢占用例均跨 2 个 tick 交替推进，QEMU 跟踪在两个不同内核线程栈上记录到 LAPIC IRQ（5 GiB 档包含位于 4 GiB 以上高地址物理内存的内核栈）。 [调度自测](BUILD.md#内核线程与调度自测)

## RISC-V 全量回归

同一份源码归档用 riscv64-elf-gcc 16.2.0、e2fsck 1.47.4 和 QEMU 11.1.3 在独立空目录执行 `make -j4 ARCH=riscv test all`，退出状态为 0。正式镜像 `minux.elf`、数据盘 `disk.ext2` 与自测镜像均正常构建。双盘分别回收到子进程状态 42 和 73，两盘各通过 44 组共 1,440 项内核自测（含任务 28/28、调度 51/51、抢占 8/8、用户态抢占 11/11、用户态故障 12/12、用户态等待 78/78、时间 11/11）。构建选择、串口与 shell 回归、QEMU 用户网络的 ICMP 与双向 UDP（含 `ping`/`udpcat`/`pcap` 与静态 IPv4）、ext2 冷重启和 `e2fsck -fn`（退出码 0）均通过。

## 启动文件校验值与 COM1 日志

本机验收产物保存在 `build-x86_64/baseline-v4.5/`。从六张 FAT32 镜像提取的 `EFI/BOOT/BOOTX64.EFI` 和 `EFI/BOOT/MINUX.ELF` 均与对应构建产物逐字节一致。六份内核 ELF 与两份静态用户 ELF（`user/init.elf`、`user-test/c_probe.elf`）均无重定位项，以下校验值在冷启动前后核对一致。

```text
437284db54a05827431c86f29ebd7b4ea6e06ceebe5432ccc62c47a7169eaf23  BOOTX64.EFI
9d7ecc909f96d8ac995c9bc15c19670dda891e5eb7215b6f3d023c39e1739a43  minux.elf
501bf3b0d5a21c827e9c0e834d1c87370f18bd24554f06a68da7067b3daac677  user/init.elf
b91752ca5b1b971ba0a620959995994c3bc7702db001d826c914155ac621423e  boot-fat32.img
9d5bdf65771e7d4e3ef41d1943a8fa1f8df90e4cda31c185511646b10f5fad0d  user-test/c_probe.elf
f52eb3f7d3bb2ae8ddc1daf8daf2cd0cc6951b1d633d7835be337779d28cc156  user-test/minux.elf
23db24819da866e246b99d8345cca77c6b6e975f3cc6166ef718cb10055d2ce6  user-test/boot-fat32.img
2501b5d8686064f61ce6b6ce45564d020bbd0b735273a081dfd55adc825085dd  memory-test/minux.elf
99656f032dee7c5b4c14b27b51cc32b37eb4bcc25ac3a984d000ff68b9362b18  memory-test/boot-fat32.img
758de6c95542f6d4e097bae304602fb5f038eaea0ca10993deb876fbed38edf0  fault-test/minux.elf
6ee906cfecca38ff80f030897cec8ae65a81cc998c2e9cd53bf41bb482ce1d03  fault-test/boot-fat32.img
96207ba5d25c80b41529b81201ae0d47b50cc7d221147de2fcb92831fc7a10cd  timer-test/minux.elf
8349b4556fff80a6961fa077074ea94d12baa31ded530fbbbd720b4bd6afc345  timer-test/boot-fat32.img
beb347392e0b959b76c7f4e46c682e06c7cdef6cd87f76785cfef025972cb86b  sched-test/minux.elf
68eff74f11fc4b46689ef786d20f7865a34b0de5b26088a6686f55ea468ac3b3  sched-test/boot-fat32.img
```

| 镜像 | 256 MiB 原始 COM1 | 5 GiB 原始 COM1 |
|---|---|---|
| 普通 | `com1-normal-256M.log` | `com1-normal-5G.log` |
| 用户态 | `com1-user-256M.log` | `com1-user-5G.log` |
| 内存 | `com1-memory-256M.log` | `com1-memory-5G.log` |
| 缺页 | `com1-fault-256M.log` | `com1-fault-5G.log` |
| 时钟 | `com1-timer-256M.log` | `com1-timer-5G.log` |
| 调度 | `com1-sched-256M.log` | `com1-sched-5G.log` |

同目录留存 `SOURCE_COMMIT`、`ENVIRONMENT`（工具链和 OVMF 校验值）、`x86-build.log`、`riscv-make-test.log`、`QEMU-MATRIX.json` 及用户态、缺页与调度镜像的 QEMU IRQ 跟踪。在产物目录执行 `shasum -a 256 -c SHA256SUMS` 和 `shasum -a 256 -c COM1-SHA256SUMS` 可核对镜像、引导文件、用户 ELF 和原始串口日志。重新格式化 FAT32 镜像可能改变卷序列号和时间戳，从固定提交复建时以 EFI 和 ELF 的 SHA-256 为复现依据。

### COM1 验收片段

```text
# com1-normal-256M.log
Minux: LAPIC timer calibrated=62467500 Hz divide=16 tick=10 Hz
user task 1: start /init
Minux x86-64: /init (C) stdout via /dev/console
Minux: x86 scheduler entering idle

# com1-user-256M.log
[       OK ] x86 Ring 3 preemption
[       OK ] x86 Ring 3 faults
[       OK ] x86 Ring 3 syscalls and exit reclaim
user task 23: start /init
Minux x86-64: /init (C) stdout via /dev/console
Minux x86-64: C probe ok: minux v4.5 initramfs read ok
[       OK ] x86 initramfs C ELF, libc I/O and fault isolation
Minux: x86 user-mode selftest passed checks=262 free_pages=52113->52113

# com1-memory-5G.log
Minux: buddy high RAM read/write phys=0x1bfc00000 order=10
[       OK ] x86 user paging (27/27)
Minux: x86 memory selftest passed

# com1-fault-256M.log
Minux: page fault selftest expected RIP=0x000000000db00420 CR2=0xffffc00000001000
Minux: x86 exception vector=0x000000000000000e error=0x0000000000000002 RIP=0x000000000db00420 CR2=0xffffc00000001000

# com1-timer-5G.log
Minux: x86 timer selftest passed ticks=11 span_ns=1002404000 min_interval_ns=96078000 max_interval_ns=104268000 monotonic_reads=2764054

# com1-sched-256M.log
timer: idle wake elapsed_ns 10ms=13302000 40ms=45350000 next_tick=101883000
preempt: two CPU-bound threads elapsed_ticks=2
preempt: deadline_ns=40000000 resumed_ns=43695000 periodic_ticks=0 busy=1
Minux: x86 scheduler selftest passed checks=90 free_pages=52119->52119
```

## 从固定提交复现

在仓库根目录运行。每次冷启动看到相应的通过标记或预期缺页现场后，按 Ctrl-A 再按 `x` 退出 QEMU，继续下一项。

```sh
check_dir=$(mktemp -d /tmp/minux-v4.5.XXXXXX)
mkdir "$check_dir/src"
git archive b9c72d5c2433a56fc9a123e43abd4ecea06efbde | tar -xf - -C "$check_dir/src"
(
    set -e
    cd "$check_dir/src"
    make -j4 ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86" all user-test memory-test fault-test timer-test sched-test
    for memory in 256M 5G; do
        for target in run run-user-test run-memory-test run-fault-test run-timer-test run-sched-test; do
            make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86" X86_QEMU_MEMORY="$memory" \
                QEMU='qemu-system-x86_64 -smp 1 -no-reboot' "$target"
        done
    done
    make -j4 ARCH=riscv ARCH_BUILD_DIR="$check_dir/riscv" test all
)
```

## 实机验收

在 v4.2–v4.4 实机通过后，从提交 `421318ca59917a08b4f0e5815aca0f7355a9772c` 构建并核对用户态自测镜像的 SHA-256。该镜像在 QEMU 与 G31XC-N100 上通过 Ring 3、系统调用及静态 C ELF 验收。实机 297 项检查通过，故障后其余用户进程继续运行，空闲页计数恢复。 [实机联合验收记录](BASELINE-v4.6.md#实机联合验收)
