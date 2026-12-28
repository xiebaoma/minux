# VMA 查找与更新

[English](README.md) | 简体中文

[vma_bench.c](vma_bench.c) 是纯用户态跨平台基准测试，只依赖标准 POSIX 接口（`mmap`、`munmap`、`fork`、`waitpid`、`getrusage`、`clock_gettime`），同一份源码可直接编译运行在 Minux（`x86_64` 与 `riscv`）、macOS 和 Linux 上。

程序内置固定种子（`0x564d415f32303236`）的 SplitMix64 生成器，在内存中确定性构造**单份大规模无规律、严格无交集的 VMA 数据集**（默认 `32768` 段，亦可通过 `--vmas N` 调整至最大 `65536`）。在提供 `/proc/<pid>/maps` 的系统（Minux 与 Linux）上，预热与清理阶段会逐段核对内核真实 VMA 区间；在 Minux 上，`fork` 场景还会通过 `getrusage(RUSAGE_CHILDREN)`（`MINUX_RUSAGE_BASE`）额外采集内核 `mm_dup` 与 `mm_destroy` 耗时。

## 运行

### 查看数据集分布

```sh
make -s -f benchmarks/Makefile BENCH=vma host
./build/benchmarks/vma/host/vma_bench --dump-dataset
```

### Minux（QEMU x86-64 或 RISC-V）

按[构建指南](../../docs/BUILD.md)准备工具链，在仓库根目录执行。`check` 目标以无界面方式启动 QEMU，在 `minux$` 下自动执行 `/bin/vma_bench` 与 `poweroff`，保存串口日志并调用 [summarize.py](summarize.py) 校验样本与离散度。

```sh
# 冒烟校验（预热 1 批 + 测量 1 批）
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv SMOKE=1 check

# 正式采样（预热 1 批 + 测量 11 批，默认 32768 段）
make -s -f benchmarks/Makefile BENCH=vma check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv check

# 如需测试更大规模（例如 65536 段），可传 VMAS=
make -s -f benchmarks/Makefile BENCH=vma VMAS=65536 check
```

冒烟日志写入 `build/benchmarks/vma/<arch>/smoke.log`，正式日志写入 `build/benchmarks/vma/<arch>/serial.log`。对比链表与增强 AVL 树时，先另存基线日志，再用 `--compare` 直接对比（脚本会自动校验两份日志的 `vmas`、`span_pages` 与 `seed` 完全一致）：

```sh
cp build/benchmarks/vma/x86_64/serial.log build/benchmarks/vma/x86_64/baseline-list.log
# 改为增强 AVL 树并重新运行 check 后：
python3 benchmarks/vma/summarize.py build/benchmarks/vma/x86_64/baseline-list.log --compare build/benchmarks/vma/x86_64/serial.log
```

也可以交互启动（`make -f benchmarks/Makefile BENCH=vma run`）或在实机 `minux$` 提示符下手动运行 `vma_bench`、`vma_bench --smoke` 或 `vma_bench --dump-dataset`。

### macOS 与 Linux（宿主机原生运行）

```sh
make -s -f benchmarks/Makefile BENCH=vma host
./build/benchmarks/vma/host/vma_bench --smoke
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check-host
make -s -f benchmarks/Makefile BENCH=vma check-host
```

（除 `host` 外，也提供 `macos` 和 `linux` 目标别名。Linux 默认 `vm.max_map_count = 65530`，默认 `32768` 段无需修改内核参数即可直接运行。）

## 数据集与工作负载

### 默认无规律数据集（`N = 32768`，`seed = 0x564d415f32303236`）

数据集以相对页偏移 `(start_page, len_pages)` 表示，运行时先通过 `mmap`/`munmap` 向操作系统取得一整段干净的虚拟地址窗口基址 `base`，再按**随机打乱的插入顺序 `insert_order[]`** 逐段映射到 `base + start_page * page_size`：

- **总虚拟跨度**：`1,147,712` 页（4 KiB 页下约 **4,483 MiB / 4.38 GiB**；16 KiB 页下约 **17,933 MiB / 17.5 GiB**；全部按需映射，未访问页不占物理内存）。
- **无规律 VMA 长度（1～256 页）**：`min=1, p50=7, p95=86, max=256`
  - `[1..2]` 页：5,019 段；`[3..8]` 页：14,638 段；`[9..32]` 页：8,185 段；`[33..96]` 页：3,901 段；`[97..256]` 页：1,025 段（可拆分段 `>= 3` 页共 27,749 段）。
- **长尾碎片空洞（1～512 页）**：`min=1, p50=2, p95=67, max=512`
  - `[1..2]` 页：17,929 个；`[3..7]` 页：8,213 个；`[8..31]` 页：4,315 个；`[32..127]` 页：1,820 个；`[128..512]` 页：491 个（可供两侧隔离 `map_hint` 的空洞 `>= 3` 页共 14,839 个）。
- **严格无交集与防合并**：每两段之间均保留至少 1 页未映射空洞；乱序建图使内核 slab 对象物理地址与未来树结构的旋转路径均呈真实非规则形态。

### 工作负载

| 场景 | 每批操作数 | 每次操作 |
| --- | ---: | --- |
| `find_gap` | 4096 | 分层随机覆盖全部 32,768 个空洞，在每个选中空洞内取随机页调用 `munmap`（POSIX 空操作），纯测系统调用 + `find_vma()` 查找 |
| `fault` | 256 | 分层随机覆盖全部 32,768 段 VMA，在段内随机页首次写 1 字节触发按需缺页，随后恢复该段原始未驻留映射 |
| `map_auto` | 256 | 调用无提示 `mmap(NULL, req_pages * page_size, ...)`，混合随机请求 `{16, 32, 64, 128, 256, 384, 512, 600}` 页（交替只读与读写权限防合并），既命中散布于树中各处的中大空洞，也覆盖大于最大内部空洞（512 页）的全树剪枝路径 |
| `map_hint` | 256 | 在 14,839 个 `>= 3` 页空洞中分层随机选取目标，在两侧各留至少 1 页隔离空洞的位置按 hint 映射 `1～4` 页随机长度 |
| `unmap` | 256 | 解除 `map_hint` 刚插入的独立变长 VMA，与映射阶段分开计时 |
| `split` | 256 | 在 27,749 段 `>= 3` 页 VMA 中分层随机选取目标，对段内随机内部页调 `munmap` 拆分为两段，随后恢复原始变长 VMA |
| `fork` | 10 | 持有全部 32,768 段未驻留异构 VMA 时执行 `fork()` + `_exit(0)` + `waitpid()`；Minux 下同步记录内核 `mm_dup` 与 `mm_destroy` 耗时 |

每批开始均按同一份固定种子的 `insert_order[]` 重新乱序建图并在批末完整释放，第 0 批预热并通过 `/proc/<pid>/maps` 逐段校验全部 32,768 个 `[start, end)`，第 1～11 批轮换各场景执行顺序。

## 链表版本基线数据（优化前）

### 测量条件

- **Minux 链表基线**：分支 `vma`（`mm->vmas` 为按地址升序的双向链表），arm64 macOS 15.7.4 宿主机，单核 x86-64 QEMU 11.1.3 TCG（`q35`、`256M`、默认 CPU、OVMF、USB 启动、无网卡）、4 KiB 页、100 Hz、HPET 单调时钟，Apple Clang 17.0.0（`-O2`）+ Zig 链接。原始日志保存在 `build/benchmarks/vma/x86_64/baseline-list.log`。
- **macOS 参考**：同一台 arm64 macOS 15.7.4 宿主机原生运行同一份 32,768 段数据集（XNU 内核、16 KiB 页、单批冒烟采样，原始日志保存在 `build/benchmarks/vma/host/macos-smoke-ref.log`）。

### Minux x86-64 QEMU 链表版本（32,768 段无规律数据集，11 批，单位：`ns/op`）

| 场景 | 中位数 `median` | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
| :--- | ---: | --- | --- | ---: | ---: |
| `find_gap` | **449,823** | [292,637, 483,327] | [289,393, 519,962] | 42.4% | 51.3% |
| `fault` | **463,676** | [305,391, 497,645] | [301,441, 545,965] | 41.5% | 52.7% |
| `map_auto` | **273,797** | [187,094, 281,043] | [186,574, 328,512] | 34.3% | 51.8% |
| `map_hint` | **463,066** | [302,992, 470,609] | [301,102, 512,426] | 36.2% | 45.6% |
| `unmap` | **905,613** | [595,195, 923,430] | [587,938, 1,016,730] | 36.2% | 47.3% |
| `split` | **910,230** | [593,086, 922,832] | [589,793, 985,320] | 36.2% | 43.5% |
| `fork` | **9,937,300** | [8,906,400, 10,159,200] | [8,838,700, 10,192,300] | 12.6% | 13.6% |
| `mm_dup` | **3,380,200** | [3,012,800, 3,445,200] | [2,991,100, 3,461,900] | 12.8% | 13.9% |
| `mm_destroy` | **4,293,100** | [4,263,100, 4,307,100] | [4,226,500, 4,338,400] | 1.0% | 2.6% |

#### 链表基线与离散度观察

1. **真实乱序 pointer chasing 代价极高**：32,768 段 VMA 占用约 529 张 slab 页（约 2.12 MiB），乱序建图后按地址遍历链表会在数百张 slab 页之间随机跳转，单次查找（`find_gap`/`fault`/`map_hint`）耗时达 **290～464 µs/op**，`unmap` 与 `split` 因 `mm_munmap()` 扫描两遍链表高达 **590～910 µs/op**（近 1 ms/次）。
2. **明显的双峰物理局部性波动（IQR 34%～42%）**：11 批数据并非随机噪声，而是同步分裂成两档——第 `{1, 7, 8, 10, 11}` 批中全部遍历父进程链表的场景同步落在低档（`find_gap` 约 289～295 µs、`unmap` 约 588～605 µs、`mm_dup` 约 2.99～3.05 ms，批内波动仅 2%～3%），而第 `{2, 3, 4, 5, 6, 9}` 批同步跳升约 1.55 倍（`find_gap` 约 450～520 µs、`unmap` 约 906～1017 µs、`mm_dup` 约 3.38～3.46 ms）；与此同时释放子进程新分配链表的 `mm_destroy` 全程稳定在 `4.29 ms`（IQR 仅 **1.0%**）。原因是 529 张父进程 slab 页（2.12 MiB）刚好跨过 x86-64 直映 2 MiB 大页及 QEMU SoftMMU TLB 容量阈值，当 `buddy` 归还合并后的空闲页分散在多个 2 MiB 物理区段时，长链表遍历就会触发大量 TLB/缓存失效。换用增强 AVL 树后，单次查找/更新只需访问约 15 个节点，预期**耗时中位数与局部性波动（IQR）都会大幅下降**。

### macOS arm64 原生参考（同份 32,768 段无规律数据集，单批冒烟 `ns/op`）

| `find_gap` | `fault` | `map_auto` | `map_hint` | `unmap` | `split` | `fork` |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 404 | 2,613 | 289 | 165,367 | 48,809 | 57,035 | 2,642,400,400 |

- 纯查找（`find_gap` 404 ns、`fault` 2.61 µs）清晰体现红黑树 $O(\log N)$ 优势；而 XNU 在 32,768 个高碎片化空洞下，内部空洞链表维护及 `vm_map_fork` 退化明显（单次 `fork` 达 2.64 s）。后续验证 Minux 增强 AVL 树以同配置 Minux x86-64 QEMU 链表日志 `baseline-list.log` 为主要对照即可。
