# Minux 性能测试

在仓库根目录执行下面的构建命令。macOS 和 Minux 共用 [fork_cow_bench.c](fork_cow_bench.c)，分别链接各自的 libc。产物位于 `build/benchmarks/` 下各平台的子目录。常规 `make` 和 `make test` 使用原来的镜像。

## macOS

```sh
make -f benchmarks/Makefile macos
build/benchmarks/macos/fork_cow_bench
```

## Minux

按[构建指南](../docs/BUILD.md)准备工具链，在以下命令中选一个启动 QEMU。x86-64 分配 4 GiB，方便测到 1 GiB。RISC-V 默认的 128 MiB 可运行基础组。

```sh
make -f benchmarks/Makefile ARCH=x86_64 X86_QEMU_MEMORY=4G run
make -f benchmarks/Makefile ARCH=riscv run
```

进入 `minux$` 后运行 `/bin/fork_cow_bench`。两边支持相同的参数。

| 参数 | 父进程额外预写的内存 | 子进程写入的页 |
| --- | --- | --- |
| 无参数 | 0、1、4、16 MiB | 0、25%、100%。0 MiB 只测直接退出 |
| `--fixed` | 16、64、256、1024 MiB | 0 页、前 1024 页 |
| `--large` | 基础组加 64、256、1024 MiB | 沿用基础组的比例，另测前 16 MiB 覆盖的页，跳过重复项 |

大内存组需要足够的物理内存。`--large` 写遍 1 GiB 时，父子进程的数据页合计可达 2 GiB，另需内核和页表空间。

## 读数

父进程先给匿名私有映射的每页写入一个字节。每轮从 `fork()` 到 `waitpid()` 回收结束，子进程对选中页的首字节写一次后退出。每组预热一批，再测 11 批，每批连续执行 10 轮。父进程在计时区间外逐页检查原值。

- `median_us` 是 11 个批次各自平均每轮耗时的中位数，单位为微秒。
- `written` 是子进程写过的页数。`COW_KiB` 是这些页覆盖的容量。固定写 1024 页在 Minux 上覆盖 4 MiB，在使用 16 KiB 页的 Mac 上覆盖 16 MiB。
- `extra_us/page` 是同一内存规模下，写入组与直接退出组的耗时中位数之差除以写入页数。它包含写入、缺页处理和退出回收等环节的增量。
