# VFS dentry 查找与目录更新

[English](README.md) | 简体中文

[dentry_bench.c](dentry_bench.c) 是纯用户态跨平台基准测试，严格保持与内核代码的边界：无需任何内核探测补丁，直接通过内核系统调用接口（`openat`、`fstatat`、`mkdirat`、`unlinkat`、`renameat`、`getdents64`）与 `/proc/meminfo` 测量 VFS 目录项缓存（dentry cache）的查找、打开、创建、删除、重命名、顺序遍历耗时以及空间开销。同一份源码可直接编译运行在 Minux（`x86_64` 与 `riscv`）、macOS 和 Linux 上。

程序内置固定种子（`0x44454e5452593236`）的 SplitMix64 生成器，在 `/tmp`（Minux 底层为 `ramfs`）下确定性构造**单份大规模、高度离散的目录项数据集**（默认 `65536` 项，可通过 `--dentries N` 在 `64`～`65536` 之间调整）：兼具 **49,152 项单目录高扇出集合（`flat/`）** 与 **跨 1,024 个子目录、深度 1～4 层、扇出呈长尾分布的异构目录树（`tree/`）**，文件名横跨 4～52 字节（同时覆盖 `< 32 B` 的 `dentry->iname` 内联存储与 `>= 32 B` 的堆外长名分配）及 5 类易碰撞命名形态，并以随机拓扑序穿插临时 `churn` 文件建删，在内核 slab 页中制造真实的非连续物理分布。

## 运行

### 查看数据集分布

```sh
make -s -f benchmarks/Makefile BENCH=dentry host
./build/benchmarks/dentry/host/dentry_bench --dump-dataset
```

### Minux（QEMU x86-64 或 RISC-V）

按[构建指南](../../docs/BUILD.md)准备工具链，在仓库根目录执行。`check` 目标以无界面方式启动 QEMU，在 `minux$` 下自动执行 `/bin/dentry_bench` 与 `poweroff`，保存串口日志并调用 [summarize.py](summarize.py) 校验全部工作负载样本、离散度（IQR）与 `/proc/meminfo` 内存快照。

```sh
# 冒烟校验（预热 1 批 + 测量 1 批）
make -s -f benchmarks/Makefile BENCH=dentry SMOKE=1 check
make -s -f benchmarks/Makefile BENCH=dentry ARCH=riscv SMOKE=1 check

# 正式采样（预热 1 批 + 测量 11 批，默认 65536 项）
make -s -f benchmarks/Makefile BENCH=dentry check
make -s -f benchmarks/Makefile BENCH=dentry ARCH=riscv check

# 如需调整目录项规模（64 ~ 65536），可传 DENTRIES=
make -s -f benchmarks/Makefile BENCH=dentry DENTRIES=16384 check
```

冒烟日志写入 `build/benchmarks/dentry/<arch>/smoke.log`，正式日志写入 `build/benchmarks/dentry/<arch>/serial.log`。对比优化前后版本时，先另存基线日志，再用 `--compare` 直接对比加速比与空间增量（脚本会自动核对两份日志的 `dentries`、`flat_entries`、`tree_dirs`、`heap_names` 与 `seed` 完全一致）：

```sh
python3 benchmarks/dentry/summarize.py \
    build/benchmarks/dentry/x86_64/baseline-list.log \
    --compare build/benchmarks/dentry/x86_64/hash.log
```

也可以交互启动（`make -f benchmarks/Makefile BENCH=dentry run`）或在实机 `minux$` 提示符下手动运行 `dentry_bench`、`dentry_bench --smoke` 或 `dentry_bench --dump-dataset`。

## 数据集、工作负载与内存指标

### 默认无规律数据集（`N = 65536`，`seed = 0x44454e5452593236`）

- **拓扑结构**：
  - `flat/` 高扇出单目录：**`49,152` 个直接子项**（`44,152` 个普通文件 + `5,000` 个空子目录），大尺度复现数万子项挂在同一父 `dentry` 下的查找、增删、改名与 `ls` 遍历场景。
  - `tree/` 多层异构目录树：**`16,384` 个条目**（`1,024` 个子目录 + `15,360` 个普通文件），深度 `1～4` 层（`d1=170, d2=3,202, d3=5,898, d4=7,114`），子目录扇出呈长尾分布（`min=0, p50=8, p95=52, max=149`），覆盖全局 dentry 哈希表跨多父节点、多级路径分量的连续解析。
- **变长文件名分布（`4～52` 字节，适配 `VFS_PATH_MAX = 128`）**：`min=4, p50=19, p95=47, max=52`
  - **内联名（`< 32 B`，命中 `dentry->iname`）**：`49,281` 项（`[4..8]=10,306`、`[9..19]=22,987`、`[20..31]=15,988`）
  - **堆分配长名（`>= 32 B`，触发 `kmalloc`）**：`16,255` 项（`[32..41]=9,795`、`[42..52]=6,460`）
- **5 类抗简单哈希退化的命名模式**：
  - `shared_prefix`（12,920 项，共享 17～18 字节长前缀如 `vfs_dentry_cache_`）、`shared_suffix`（13,169 项，共享多段后缀如 `_config.toml`）、`dotfile`（12,682 项，`.` 开头隐藏项）、`segmented`（13,416 项，`_`/`-` 分段标识符含扩展名）、`token`（13,349 项，高熵随机串）。
- **物理 slab 离散化**：全部 65,536 项通过 Kahn 随机就绪池打乱为随机拓扑序，将 `flat/` 与 `tree/` 穿插创建，同时每 64 次插入穿插一批短/长名临时 `churn` 文件的创建与随机释放（建图结束时清空 `churn`），打破内核 `128 B` / `64 B` slab 槽位的顺序物理局部性。

### 工作负载

| 场景 | 每批操作数 | 每次操作与覆盖路径 |
| --- | ---: | --- |
| `lookup_flat` | 2048 | 在 `flat/` 全部 49,152 个子项中分层随机抽样并洗牌，调用 `fstatat(flat_fd, name, ...)`，纯测单目录高扇出 VFS dentry 缓存命中查找（不进入底层 `ramfs`） |
| `lookup_tree` | 2048 | 在 `tree/` 全部 16,384 个多层路径（2～5 级分量）中分层随机调用 `fstatat(arena_fd, rel_path, ...)`，测跨多父节点的 `path_walk()` 连续 dentry 命中查找 |
| `open_close` | 1024 | 在 `flat/` 的 44,152 个普通文件中分层随机执行 `openat(O_RDONLY)` + `close()`，测 VFS 命中查找 + 文件对象打开/关闭全路径 |
| `lookup_miss` | 512 | 对与 `flat/` 同分布但严格不存在的 512 个名字调用 `fstatat()`（校验 `ENOENT`），测 VFS dentry 未命中及回落底层 `ramfs_lookup()` 的开销 |
| `create` | 256 | 向满载 49,152 项的 `flat/` 中调用 `openat(O_CREAT \| O_EXCL \| O_RDWR)` + `close()` 新建 256 个变长文件（与 `unlink` 独立计时） |
| `unlink` | 256 | 以不同随机排列调用 `unlinkat()` 删除刚新建的 256 个文件，恢复原目录集合并校验旧项不可见 |
| `rename` | 256 | 在 `flat/` 中分层随机抽取 256 个普通文件，调用 `renameat()` 改名为交替 `< 32 B` / `>= 32 B` 的目标名（校验新名命中、旧名 `ENOENT`，随后恢复原名），覆盖内联/堆切换与哈希重定位 |
| `readdir` | 4 | 打开 `flat/` 并直接以内核 `getdents64`（32 KiB 静态缓冲区，零 `malloc`）完整枚举全部 `49,154` 条目录项（含 `.` 与 `..`），验证顺序遍历性能 |

第 0 批完整预热并执行模式位、旧名失效与条数自检；第 1～11 批轮换 7 个驱动的执行顺序，消除固定顺序漂移。

### 空间开销采样（`/proc/meminfo`）

程序在测试前预先触达全部用户态 `.bss` 静态缓冲区（运行期零 `malloc`、零用户态按需缺页），随后在三个时间点直接 `open/read/close` 读取 `/proc/meminfo`：

1. `free_before_kb`：建树前的内核空闲页容量（同一内存配置下对比新旧内核，可直接反映静态 `.bss` 或启动期全局哈希表的固定空间占用）；
2. `free_loaded_kb`：65,536 个目录项全部驻留后的空闲页容量（`dataset_kb = free_before_kb - free_loaded_kb` 为数据集动态内核内存占用；新旧版本 `free_loaded_kb` 之差即为「空间换时间」的峰值总额外内存开销）；
3. `free_after_kb`：完整摘除目录树后的空闲页容量（校验目录项与底层节点回收，并反映动态扩容全局哈希表的常驻保留容量）。

## 双向链表基线结果（`834e0c1`）

### 测量条件

- **基线版本**：提交 `834e0c1`（VFS `dentry_find_cached()` 线性遍历父目录 `children` 双向链表；`sizeof(struct dentry) = 112 B`，128 B slab 档位；`/tmp` 底层为 `ramfs`）。
- **测试环境**：arm64 macOS 15.7.4 宿主机，单核 x86-64 QEMU 11.1.3 TCG（`q35`、`256M`、`-smp 1`、OVMF、USB 启动、无网卡）、4 KiB 页、100 Hz、HPET 单调时钟，Apple Clang 17.0.0（`-O2`）+ Zig 链接。全量 1 批预热 + 11 批正式采样总耗时 `1m 48s`。原始串口日志保存在 `build/benchmarks/dentry/x86_64/baseline-list.log`。

### 耗时明细（65,536 项无规律数据集，11 批，单位：`ns/op`）

| 场景 | 中位数 `median` | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
| :--- | ---: | --- | --- | ---: | ---: |
| `lookup_flat` | **197,549.8** | [190,945.3, 201,423.8] | [188,123.0, 244,246.1] | 5.3% | 28.4% |
| `lookup_tree` | **5,163.6** | [5,087.4, 5,234.9] | [4,994.6, 5,287.6] | 2.9% | 5.7% |
| `open_close` | **195,050.8** | [191,261.7, 203,689.5] | [187,314.5, 214,274.4] | 6.4% | 13.8% |
| `lookup_miss` | **2,014,142.6** | [1,775,252.0, 2,118,494.1] | [1,581,929.7, 2,276,320.3] | 17.0% | 34.5% |
| `create` | **2,915,910.2** | [2,793,152.3, 3,116,355.5] | [2,599,418.0, 3,251,472.7] | 11.1% | 22.4% |
| `unlink` | **2,009,578.1** | [1,812,937.5, 2,156,156.2] | [1,605,117.2, 2,285,066.4] | 17.1% | 33.8% |
| `rename` | **3,645,871.1** | [3,202,554.7, 3,766,710.9] | [3,027,648.4, 3,909,519.5] | 15.5% | 24.2% |
| `readdir` | **60,754,750.0** | [59,512,500.0, 61,619,750.0] | [57,898,500.0, 64,127,250.0] | 3.5% | 10.3% |

- **测试区生命周期**：`build = 42,359.5 ms`（`646.4 µs/entry`），`teardown = 1,302.3 ms`。

### 内存基线（`/proc/meminfo`，单位：`kB`）

| 指标 | 基线数值 | 说明 |
| :--- | ---: | :--- |
| `total_kb` | `207,320` | buddy 接管的可用物理页总量 |
| `free_before_kb` | `196,708` | 建树前空闲内存（用户态 `.bss` 已预触达） |
| `free_loaded_kb` | `168,584` | 65,536 项满载驻留时空闲内存 |
| `free_after_kb` | `196,708` | 销毁测试区后空闲内存（与建树前完全一致，`retained_kb = 0`） |
| `dataset_kb` | **`28,124`** | 65,536 项内核动态内存占用（约 **27.46 MiB**，折合 **`439.4 B/entry`**） |

### 基线现象解读

1. **纯 VFS 缓存命中瓶颈清晰**：`lookup_flat`（`197.5 µs/op`，IQR `5.3%`）与 `open_close`（`195.1 µs/op`，IQR `6.4%`）完全命中 VFS dentry 缓存、不经过底层 `ramfs`，平均每次需要扫描 `24,576` 个散乱分布在 128 B slab 页上的 `struct dentry`；多层目录树 `lookup_tree` 虽然单层扇出远小于 `flat/`，但 2～5 级路径累计扫描仍达 `5.16 µs/op`（IQR `2.9%`）。
2. **未命中与更新路径包含 VFS + 底层 `ramfs` 两段扫描**：`lookup_miss`（`2.01 ms`）、`create`（`2.92 ms`）、`unlink`（`2.01 ms`）与 `rename`（`3.65 ms`）中，VFS 扫完整条 `49,152` 项 `dentry` 链约占 ~`0.40 ms`（`rename` 扫旧名+新名约 `0.60 ms`），其余部分来自未修改的 `ramfs` 单链表（`256 B` slab 工作集约 12.6 MiB，跨越缓存/TLB 容量边界）；优化 VFS 全局哈希表后，纯缓存命中路径将呈现数量级跃升，而未命中与增删改路径将干净地剥离掉 VFS 扫描开销。
3. **内存基线零漂移**：建树前与销毁后 `MemFree` 精确相等（`196,708 kB`），满载占用 `28,124 kB`（`439.4 B/entry`），为后续量化全局 dentry 哈希表的「空间换时间」开销提供了精确的页级基准。
