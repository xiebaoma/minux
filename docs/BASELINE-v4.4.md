# Minux v4.4 验收基线

2026-12-16 从源码提交 `987bccc339a4153a63e57e07dda3221307ccde00` 的归档在空目录构建。x86-64 的十次单核 QEMU 冷启动及 RISC-V 全量回归通过。2026-12-18，G31XC-N100 通过当前累积实现的时钟和调度自测。启动横幅沿用现有的 v4.2 引导器和 v4.3 内核标识，以下提交与校验值对应 QEMU 验收产物。 [v4.3 验收基线](BASELINE-v4.3.md)

## x86-64 QEMU 冷启动

宿主为 macOS 15.7.4 arm64，使用 GNU Make 3.81、Apple Clang 17.0.0（`clang-1700.0.13.5`）、Zig 0.15.2（LLD 20.1.2）、mtools 4.0.50 和 QEMU 11.1.3。每次用 `q35`、TCG 和 `-smp 1` 启动，从只读虚拟 U 盘加载 64 MiB FAT32 镜像，并使用新的 OVMF 变量文件副本。验收根据 COM1 标记与宿主机超时判定。 [构建说明](BUILD.md#macos-构建与启动-x86-64)

| 镜像 | 256 MiB | 5 GiB |
|---|---|---|
| 普通 `run` | 切到 `CR3=0x0dd21000`，52,136 个空闲页，进入 idle | 切到 `CR3=0x7dd23000`，1,287,592 个空闲页，进入 idle |
| 内存 `run-memory-test` | 82/82 项通过，耗尽并归还后空闲计数恢复 | 82/82 项通过，`0x1bfc00000` 起的 order-10 块读写与归还通过 |
| 缺页 `run-fault-test` | `RIP=0x0dd1d9e0` | `RIP=0x7dd1f9e0` |
| 时钟 `run-timer-test` | 连续 11 个 tick，10 个间隔合计 1,002.427 ms，单次间隔 96.910–104.806 ms，3,186,961 次单调时间读取通过 | 连续 11 个 tick，10 个间隔合计 1,001.958 ms，单次间隔 97.046–104.574 ms，3,145,033 次单调时间读取通过 |
| 调度 `run-sched-test` | 90 项检查通过，空闲页计数回到 52,134 | 90 项检查通过，空闲页计数回到 1,287,590 |

普通镜像的 QEMU 寄存器状态为 `HLT=1`、`IF=1`。内存检查包括 memblock 15 项、buddy 18 项和 slab 49 项。两档缺页均报告向量 `0x0e`、错误码 `0x02`、`CR2=0xffffc00000001000`。`RIP` 与镜像中 `x86_page_fault_probe` 的运行时地址一致，异常现场与 QEMU CPU 跟踪一致。 [缺页诊断自测](BUILD.md#缺页诊断自测)

### 定时唤醒与抢占

idle 用例先登记 40 ms 等待，再登记 10 ms 等待。两档均由 LAPIC 唤醒 idle，线程按截止时间顺序恢复。抢占用例中，两个忙跑线程仅凭时钟中断跨 2 个 tick 交替推进。QEMU 在两个不同线程栈上记录到 LAPIC IRQ，线程恢复后的 IF 检查通过。

| 内存 | idle 中的 10 ms 等待 | idle 中的 40 ms 等待 | 下一个调度 tick | 忙跑期间的 40 ms 等待 |
|---|---:|---:|---:|---:|
| 256 MiB | 13.322 ms | 44.376 ms | 104.720 ms | 41.926 ms |
| 5 GiB | 11.342 ms | 41.410 ms | 96.202 ms | 44.811 ms |

idle 用例的三项时间从同一起点计量。忙跑用例从睡眠线程开始等待计量，该线程在忙跑线程退出前、下一个周期 tick 前恢复。 [调度自测](BUILD.md#内核线程与调度自测)

## RISC-V 全量回归

同一份源码归档用 riscv64-elf-gcc 16.2.0 和 QEMU 11.1.3 在独立空目录执行 `make -j4 ARCH=riscv test`，退出状态为 0。双盘分别回收到子进程状态 42 和 73。两盘各通过任务 28/28、调度 51/51、抢占 8/8、用户态抢占 11/11 和时间 11/11。构建选择、串口与 shell 回归、QEMU 用户网络的 ICMP 与双向 UDP、ext2 冷重启和 `e2fsck -fn` 均通过。

## 启动文件校验值与 COM1 日志

本机验收产物保存在 `build-x86_64/baseline-v4.4/`。从五张 FAT32 镜像提取的 `EFI/BOOT/BOOTX64.EFI` 和 `EFI/BOOT/MINUX.ELF` 均与对应构建产物逐字节一致。五份 ELF 均无重定位项，以下校验值在冷启动前后核对一致。

```text
437284db54a05827431c86f29ebd7b4ea6e06ceebe5432ccc62c47a7169eaf23  BOOTX64.EFI
c44641e8b855df7ed54d13e8f5c2381a24c2276b10a79a58a43928b0d29b553d  minux.elf
cb334259abec03ccf838e63076a4ecf14a5573fb0a38ef6fc5f56575f458acf2  boot-fat32.img
69f204e9a68fb1133e70b0577c2c1deb1599dc429dd94c7ddc87c75f956670c8  memory-test/minux.elf
6b941f4a77af43a4f6a0ea7305ff1a7f322e4d354fca0c24ce4a104a2e556abf  memory-test/boot-fat32.img
74e143ee77c09432ad6a5da552df7b651588c5c14474d7eec784f8ad4d5c88f8  fault-test/minux.elf
240d6fc68b79f36924b8fb0974eb276322609c4095aba6ab012e97d31c2fccba  fault-test/boot-fat32.img
ed049155eb35f47916f3d04082df5711e27ee00f2d56b9ed8e7f41aa7851bf85  timer-test/minux.elf
c960f0c6abbe333e5a570d34a403d7e591d4fca3a4641ebd1ab1aa6937039333  timer-test/boot-fat32.img
74d9f88c3988ee3d403ebe6c59383a82ddf3672131ee57163734c71d864904ba  sched-test/minux.elf
4d08df40fe98e40eb101acdca07c37b2b50027e6600b4ce820ddf496568ddceb  sched-test/boot-fat32.img
```

| 镜像 | 256 MiB 原始 COM1 | 5 GiB 原始 COM1 |
|---|---|---|
| 普通 | `com1-normal-256M.log` | `com1-normal-5G.log` |
| 内存 | `com1-memory-256M.log` | `com1-memory-5G.log` |
| 缺页 | `com1-fault-256M.log` | `com1-fault-5G.log` |
| 时钟 | `com1-timer-256M.log` | `com1-timer-5G.log` |
| 调度 | `com1-sched-256M.log` | `com1-sched-5G.log` |

同目录留存 `SOURCE_COMMIT`、`ENVIRONMENT`（工具链和 OVMF 校验值）、`x86-build.log`、`riscv-make-test.log`、`QEMU-MATRIX.json` 及缺页与调度镜像的 QEMU IRQ 跟踪。在产物目录执行 `shasum -a 256 -c SHA256SUMS` 和 `shasum -a 256 -c COM1-SHA256SUMS` 可核对镜像、引导文件和原始串口日志。重新格式化 FAT32 镜像可能改变卷序列号和时间戳，从固定提交复建时以 EFI 和 ELF 的 SHA-256 为复现依据。

### COM1 验收片段

```text
# com1-normal-256M.log
Minux: ACPI APIC ID=0 LAPIC=0x00000000fee00000 HPET=0x00000000fed00000 HPET period=10000000 fs
Minux: LAPIC timer calibrated=62480000 Hz divide=16 tick=10 Hz
Minux: x86 scheduler entering idle

# com1-memory-5G.log
Minux: buddy high RAM read/write phys=0x1bfc00000 order=10
Minux: x86 memory selftest passed

# com1-fault-256M.log
Minux: x86 exception vector=0x000000000000000e error=0x0000000000000002 RIP=0x000000000dd1d9e0 CR2=0xffffc00000001000

# com1-timer-5G.log
Minux: x86 timer selftest passed ticks=11 span_ns=1001958000 min_interval_ns=97046000 max_interval_ns=104574000 monotonic_reads=3145033

# com1-sched-256M.log
timer: idle wake elapsed_ns 10ms=13322000 40ms=44376000 next_tick=104720000
preempt: two CPU-bound threads elapsed_ticks=2
preempt: deadline_ns=40000000 resumed_ns=41926000 periodic_ticks=0 busy=1
Minux: x86 scheduler selftest passed checks=90 free_pages=52134->52134
```

## 从固定提交复现

在仓库根目录运行。每次冷启动看到相应的通过标记或预期缺页现场后，按 Ctrl-A 再按 `x` 退出 QEMU，继续下一项。

```sh
check_dir=$(mktemp -d /tmp/minux-v4.4.XXXXXX)
mkdir "$check_dir/src"
git archive 987bccc339a4153a63e57e07dda3221307ccde00 | tar -xf - -C "$check_dir/src"
(
    set -e
    cd "$check_dir/src"
    make -j4 ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86" all memory-test fault-test timer-test sched-test
    for memory in 256M 5G; do
        for target in run run-memory-test run-fault-test run-timer-test run-sched-test; do
            make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86" X86_QEMU_MEMORY="$memory" \
                QEMU='qemu-system-x86_64 -smp 1 -no-reboot' "$target"
        done
    done
    make -j4 ARCH=riscv ARCH_BUILD_DIR="$check_dir/riscv" test
)
```

## 实机验收

在 v4.2 和 v4.3 实机通过后，从提交 `421318ca59917a08b4f0e5815aca0f7355a9772c` 构建的时钟与调度自测镜像分别在 QEMU 与 G31XC-N100 上启动。实机连续 11 个计时 tick、单调时间、102 项调度检查全部通过，记录了到期唤醒时间、两条忙跑线程的抢占和空闲页回收结果。 [实机联合验收记录](BASELINE-v4.6.md#实机联合验收)
