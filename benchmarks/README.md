# Minux 性能测试

在仓库根目录执行下面的构建命令。macOS 和 Minux 共用[只读测试](fork_read_bench.c)和[写时复制测试](fork_cow_bench.c)的源码，分别链接各自的 libc。产物位于 `build/benchmarks/` 下各平台的子目录。常规 `make` 和 `make test` 使用原来的镜像。

## macOS

```sh
make -f benchmarks/Makefile macos
build/benchmarks/macos/fork_read_bench --large
build/benchmarks/macos/fork_cow_bench
```

## Minux

按[构建指南](../docs/BUILD.md)准备工具链，在以下命令中选一个启动 QEMU。x86-64 分配 4 GiB，方便测到 1 GiB。RISC-V 默认的 128 MiB 可运行基础组。

```sh
make -f benchmarks/Makefile ARCH=x86_64 X86_QEMU_MEMORY=4G run
make -f benchmarks/Makefile ARCH=riscv run
```

进入 `minux$` 后运行 `/bin/fork_read_bench` 或 `/bin/fork_cow_bench`。两个平台使用相同的参数。

## fork_read_bench 只读测试

默认测 1、4、16 MiB。在有足够内存的机器上运行 `/bin/fork_read_bench --large`，追加 64、256、1024 MiB。父进程在计时前对匿名私有映射的每页写入一个字节。子进程按地址顺序对每页首字节做一次只读访问，校验总和。这个测试测的是逐页访问的成本，读 1 GiB 映射时实际读取的字节数等于页数。

每种规模轮换执行三种场景，每种预热一次，再取 11 个独立子进程的中位数。时间单位为微秒。

| 场景 | 输出列 | 计时范围 |
| --- | --- | --- |
| 直接退出 | `empty_us` | 父进程从调用 `fork()` 到 `waitpid()` 回收完成 |
| 读一遍再退出 | `read_us` | 同上，包含子进程逐页读取和校验。比较整个任务的速度看这一列 |
| 同一子进程连续读两遍 | `first_us`、`second_us` | 在子进程内单独计时每遍读取，校验和管道传输在计时区间外 |

`faults1` 和 `faults2` 分别记录两遍扫描前后子进程 `getrusage(RUSAGE_SELF)` 的 `ru_minflt + ru_majflt` 增量，计数覆盖整个子进程。比较两个平台时记下页大小和模拟器配置，尤其要区分首次读取和进程创建到回收的整轮耗时。

## fork_cow_bench 写时复制测试

| 参数 | 父进程额外预写的内存 | 子进程写入的页 |
| --- | --- | --- |
| 无参数 | 0、1、4、16 MiB | 0、25%、100%。0 MiB 只测直接退出 |
| `--fixed` | 16、64、256、1024 MiB | 0 页、前 1024 页 |
| `--fresh` | 16、64、256、1024 MiB | 同 `--fixed`，每批重新映射并预写，分开测首次和重复 fork |
| `--large` | 基础组加 64、256、1024 MiB | 沿用基础组的比例，另测前 16 MiB 覆盖的页，跳过重复项 |

大内存组需要足够的物理内存。`--large` 写遍 1 GiB 时，父子进程的数据页合计可达 2 GiB，另需内核和页表空间。

### 读数

父进程先给匿名私有映射的每页写入一个字节。每轮从 `fork()` 到 `waitpid()` 回收结束，子进程对选中页的首字节写一次后退出。每组预热一批，再测 11 批，每批连续执行 10 轮。父进程在计时区间外逐页检查原值。

- `median_us` 是 11 个批次各自平均每轮耗时的中位数，单位为微秒。
- `written` 是子进程写过的页数。`COW_KiB` 是这些页覆盖的容量。固定写 1024 页在 Minux 上覆盖 4 MiB，在使用 16 KiB 页的 Mac 上覆盖 16 MiB。
- `extra_us/page` 是同一内存规模下，写入组与直接退出组的耗时中位数之差除以写入页数。它包含写入、缺页处理和退出回收等环节的增量。

### v5.1 单核 x86-64 基线

在根目录构建并启动一次 4 GiB 的 x86-64 镜像，保存串口输出。

```sh
mkdir -p build/benchmarks
make -s -f benchmarks/Makefile ARCH=x86_64 X86_QEMU_MEMORY=4G run | tee build/benchmarks/run.log
```

在 `minux$` 下依次执行以下命令。每次等提示符返回再输入下一条。

```sh
fork_cow_bench --fixed
fork_cow_bench --fresh
fork_cow_bench --profile
poweroff
```

关机后在宿主机转换日志。脚本也支持分开采集的两份日志，先传整轮计时日志，再传阶段统计日志。

```sh
python3 benchmarks/fork_baseline.py build/benchmarks/run.log > build/benchmarks/baseline.csv
```

`--fixed` 在同一映射上重复 fork。`batch_ns` 按执行顺序列出 11 批正式样本的总纳秒数。`--fresh` 每批重新映射并预写，单独测首轮和后续十轮。父进程在计时外逐页校验。`fresh` 标明 MiB、写入页数和批号（0 为预热），`elapsed_ns` 给出两段的总纳秒数。

`--profile` 复用 `--fresh` 场景，父进程在每次 `waitpid()` 回收前后调用 `getrusage(RUSAGE_CHILDREN, ...)`，取 `ru_mm_dup`、`ru_mm_destroy` 的差值。每次只回收一个子进程。每行 `fork_mm` 由父进程输出，依次给出阶段、PID、纳秒数、扫描的末级槽位、有效叶项访问、页表页、数据页引用操作和原先可写的叶项数。该组额外执行查询和打印，脚本只提取阶段统计，整轮时间来自前两组。详见[接口说明](../docs/SCHED.md#minux-地址空间统计)和[基线数据](../docs/BASELINE-v5.1.md)。
