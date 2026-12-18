# Minux v4.3 验收基线

2026-12-15 从源码提交 `734aac00a0bad0b79d98f7c9fdf2a6f84c8a0886` 在空目录重建并完成 QEMU 回归。2026-12-18，G31XC-N100 通过当前累积实现的内存和缺页自测。 [v4.2 验收基线](BASELINE-v4.2.md)

## x86-64 冷启动

在 macOS 15.7.4 arm64 上使用 GNU Make 3.81、Apple Clang 17.0.0、Zig 0.15.2（LLD 20.1.2）、mtools 4.0.50 和 QEMU 11.1.3。三张 64 MiB FAT32 镜像都通过 QEMU `q35`、TCG 和随附的 OVMF 从只读虚拟 U 盘冷启动。每次启动使用新的 OVMF 变量副本。 [构建说明](BUILD.md#macos-构建与启动-x86-64)

| 内存 | 普通镜像 | 内存自测镜像 | 缺页自测镜像 |
|---|---|---|---|
| 256 MiB | 切换 `CR3`，启动栈可用，buddy/slab 初始化后有 52,141 个空闲页 | 82/82 项通过，耗尽并归还后各阶空闲块计数恢复 | 向量 `0x0e`，错误码 `0x02`，`RIP=0x0dd21090`，`CR2=0xffffc00000001000` |
| 5 GiB | 切换 `CR3`，启动栈可用，buddy/slab 初始化后有 1,287,597 个空闲页 | 82/82 项通过，从 buddy 分配 `0x1bfc00000` 起的 order-10 块，读写通过，归还后计数恢复 | 向量 `0x0e`，错误码 `0x02`，`RIP=0x7dd23090`，`CR2=0xffffc00000001000` |

两档的 82 项内存检查分别是 memblock 15 项、buddy 18 项、slab 49 项。缺页镜像在切换到内核页表后触发异常。两个 `RIP` 都与对应 ELF 的测试指令运行时地址相符，异常向量、错误码、`RIP` 和 `CR2` 与 QEMU CPU 追踪一致。实机验收时以当前启动打印的预期 `RIP` 为对照。 [缺页诊断自测](BUILD.md#缺页诊断自测)

## RISC-V 回归

同一源码提交在另一个空构建目录运行 `make -j4 test`，退出状态为 0。架构构建检查通过，双盘各通过 memblock 15/15、buddy 22/22、slab 52/52 及其余内核和串口回归，磁盘子程序分别返回 42 和 73。QEMU 用户网络、ext2 持久化重启和 `e2fsck -fn` 均通过。

## 镜像校验值和日志

本机产物保存在 `build-x86_64/baseline-v4.3/`，包括 `SOURCE_COMMIT`、`SHA256SUMS`、`x86-build.log`、`riscv-make-test.log` 和六份原始 `com1-{normal,memory,fault}-{256M,5G}.log`。从三张 FAT32 镜像提取的 EFI 和 ELF 均与对应构建产物逐字节一致。全部 SHA-256 在冷启动前后核对一致。

```text
437284db54a05827431c86f29ebd7b4ea6e06ceebe5432ccc62c47a7169eaf23  BOOTX64.EFI
65227e948cb2ef816c4411f32112fcf4f666a72a7e610fbdb5f55a6800800b8d  minux.elf
12c8d833bec56099cbe41c4e8681e5a8a4183e6d5185e4b13f3668452dce8a9d  boot-fat32.img
e981819f723158cda32208d122a68368f7c692fc178edca22fce866ad9f77c85  memory-test/minux.elf
952c2573289277505d0761864480de028d8f3c2d04d200e404c8223bf82962ec  memory-test/boot-fat32.img
7438e764ba741785f1a0559b2d794cb6ecdca7707fab7edf6cbae4c377913c31  fault-test/minux.elf
9286ea73223f295193a19f301c02c91618a7eba10ec641b6c785cfc58c8920dc  fault-test/boot-fat32.img
```

在产物目录执行 `shasum -a 256 -c SHA256SUMS` 校验这次留存的文件。重新格式化 FAT32 镜像可能改变卷序列号和时间戳，从固定提交复建时可直接对照 EFI 和 ELF 的 SHA-256。

## 从固定提交复现

在仓库根目录运行。每次 QEMU 显示本场景的结果后，按 Ctrl-A 再按 `x` 继续下一次冷启动。

```sh
check_dir=$(mktemp -d /tmp/minux-v4.3.XXXXXX)
mkdir "$check_dir/src"
git archive 734aac00a0bad0b79d98f7c9fdf2a6f84c8a0886 | tar -xf - -C "$check_dir/src"
(
    set -e
    cd "$check_dir/src"
    make -j4 ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86" all memory-test fault-test
    for memory in 256M 5G; do
        for target in run run-memory-test run-fault-test; do
            make ARCH=x86_64 ARCH_BUILD_DIR="$check_dir/x86" X86_QEMU_MEMORY="$memory" "$target"
        done
    done
    make -j4 test ARCH_BUILD_DIR="$check_dir/riscv"
)
```

## 实机验收

在 v4.2 固件交接通过后，从提交 `421318ca59917a08b4f0e5815aca0f7355a9772c` 构建的内存和缺页自测镜像分别在 QEMU 与 G31XC-N100 上启动。实机核对 EFI/ELF 的 SHA-256，151 项内存检查通过，缺页现场与预期地址一致。 [实机联合验收记录](BASELINE-v4.6.md#实机联合验收)
