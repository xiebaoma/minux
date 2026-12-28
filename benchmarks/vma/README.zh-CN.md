# VMA 查找与更新

[English](README.md) | 简体中文

[vma_bench.c](vma_bench.c) 是纯用户态跨平台基准测试，只依赖标准 POSIX 接口（`mmap`、`munmap`、`fork`、`waitpid`、`getrusage`、`clock_gettime`），同一份源码可直接编译运行在 Minux（`x86_64` 与 `riscv`）、macOS 和 Linux 上。

在提供 `/proc/<pid>/maps` 的系统（Minux 与 Linux）上，预热与清理阶段还会自动核对测试区内的真实 VMA 区间和数量；在 Minux 上，`fork` 场景还会通过 `getrusage(RUSAGE_CHILDREN)`（`MINUX_RUSAGE_BASE`）额外采集内核 `mm_dup` 与 `mm_destroy` 阶段的耗时。

## 运行

### Minux（QEMU x86-64 或 RISC-V）

按[构建指南](../../docs/BUILD.md)准备工具链，在仓库根目录执行。`check` 目标以无界面方式启动 QEMU，在 `minux$` 下自动执行 `/bin/vma_bench` 与 `poweroff`，保存串口日志并调用 [summarize.py](summarize.py) 校验样本。

```sh
# 冒烟校验（每个规模预热 1 批 + 测量 1 批）
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv SMOKE=1 check

# 正式采样（每个规模预热 1 批 + 测量 11 批）
make -s -f benchmarks/Makefile BENCH=vma check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv check
```

冒烟日志写入 `build/benchmarks/vma/<arch>/smoke.log`，正式日志写入 `build/benchmarks/vma/<arch>/serial.log`。也可以交互启动（`make -f benchmarks/Makefile BENCH=vma run`）或在实机 `minux$` 提示符下手动运行 `vma_bench` 或 `vma_bench --smoke`。

### macOS 与 Linux（宿主机原生运行）

使用宿主机 C 编译器（`HOST_CC`，默认 `cc`）直接编译并运行：

```sh
# 构建原生程序 build/benchmarks/vma/host/vma_bench
make -s -f benchmarks/Makefile BENCH=vma host

# 直接运行（输出原始采样记录与各场景中位 ns/op 汇总表）
./build/benchmarks/vma/host/vma_bench

# 或直接运行并用 summarize.py 校验汇总
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check-host
make -s -f benchmarks/Makefile BENCH=vma check-host
```

（除 `host` 外，也提供 `macos` 和 `linux` 目标别名。）

重新汇总已保存的日志文件：

```sh
python3 benchmarks/vma/summarize.py build/benchmarks/vma/x86_64/serial.log
```

## 工作负载

每档规模 $N \in \{16, 64, 256, 1024, 4096\}$ 先预留一段 $6N$ 页的连续虚拟区间，再自高向低挖出 $N$ 个三页宽空洞，得到 $N$ 个互不相邻、按需分配的三页匿名 VMA。段间空洞可防止 Linux 与 macOS 自动合并相邻映射；测试全程使用静态数组，不触发堆分配以免干扰虚拟地址布局。

| 场景 | 每批操作数 | 每次操作 |
| --- | ---: | --- |
| `find_gap` | 4096 | 对打乱后的三页空洞中间页调用 `munmap`（POSIX 空操作），不改动 VMA 也不访问页表，测量系统调用加 VMA 查找耗时 |
| `fault` | 64 | 对打乱后的未驻留三页 VMA 中间页首次写入 1 字节，测量 VMA 命中查找与匿名零页按需缺页路径 |
| `map_auto` | 64 | 调用无提示 `mmap(NULL, 4 * page_size, ...)`，交替使用只读与读写权限避免相邻映射合并，且四页请求无法落入测试区内的三页空洞 |
| `map_hint` | 64 | 在打乱后的三页空洞中间页按 hint 映射一页，两侧各留一页未映射空洞以防被内核与相邻 VMA 合并 |
| `unmap` | 64 | 解除 `map_hint` 刚插入的独立单页 VMA，与映射阶段分开计时 |
| `split` | 64 | `munmap` 解除打乱后的三页 VMA 中间页，将其拆分为左右两段单页 VMA |
| `fork` | 16 | 在持有 $N$ 个未驻留 VMA 的父进程中执行 `fork()` + 子进程立即 `_exit(0)` + `waitpid()`；Minux 下同时通过 `getrusage` 记录内核 `mm_dup` 与 `mm_destroy` 耗时 |

会改动映射状态的场景（`fault`、`map_hint`/`unmap`、`split`）均在计时区间外将目标槽位恢复为未驻留的三页 VMA，确保每批和每个场景面对相同的 $N$ 段结构。第 0 批用于预热，第 1～11 批轮换各场景执行顺序。

## 计时与日志

使用 `clock_gettime(CLOCK_MONOTONIC)` 计时。布局构造、随机排列生成、映射恢复、`/proc/<pid>/maps` 校验与终端输出均在计时区间外。

- `vma_begin <mode> <batches> <page_bytes>` 依次记录运行模式（`smoke` 或 `full`）、正式批数和系统页字节数。
- `vma_ns <vmas> <workload> <ops> <b1> ... <bK>` 依次记录 VMA 数、场景名、每批操作数及各正式批的总纳秒数。
- `vma_mm <vmas> <dup|destroy> <ops> <b1> ... <bK>`（仅 Minux）记录 `fork` 各正式批中通过 `getrusage(RUSAGE_CHILDREN)` 取得的内核 `mm_dup` 与 `mm_destroy` 总纳秒数。
- `vma_end` 标记采样完成，正式模式下随后直接输出中位 `ns/op` 汇总表。
