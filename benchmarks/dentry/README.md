# VFS dentry lookup and directory updates

English | [简体中文](README.zh-CN.md)

[dentry_bench.c](dentry_bench.c) is a portable user-space benchmark with a strict user/kernel boundary: without any kernel probe patches, it invokes kernel syscall interfaces directly (`openat`, `fstatat`, `mkdirat`, `unlinkat`, `renameat`, `getdents64`) alongside `/proc/meminfo` to measure VFS dentry cache and backing-filesystem lookup, open/close, create, unlink, rename, sequential directory traversal, and kernel memory overhead. The same source file compiles and runs directly on Minux (`x86_64` and `riscv`), macOS, and Linux.

The program embeds a fixed-seed (`0x44454e5452593236`) SplitMix64 generator that deterministically builds **a single large, highly dispersed dentry dataset** under `/tmp` (backed by `ramfs` on Minux; default `65536` entries, configurable from `64` to `65536` via `--dentries N`). It combines **a 49,152-entry high-fanout directory (`flat/`)** with **a 16,384-entry multi-level directory tree (`tree/`, 1,024 subdirectories across depths 1–4 with heavy-tailed fanout)**, spans 4–52 byte filenames (covering both `< 32 B` inline storage and `>= 32 B` heap-allocated names) across 5 collision-prone naming patterns, and interleaves randomized topological insertion with temporary `churn` file allocations/unlinks to fragment kernel slab pages realistically.

On the `65,536`-entry irregular shuffled dataset, upgrading from linked lists to hash tables + doubly linked lists in two stages (with zero changes to `dentry_bench.c`) shows the exact layered impact:
1. **Stage 1 — VFS global dentry hash table only (`eb32cea`, [fs/dcache.c](../../fs/dcache.c))**: pure cache-hit paths jump **`83.4×` (`lookup_flat`) and `65.0×` (`open_close`)**, while miss and mutation paths gain **`1.72×–2.39×`** with `ramfs` still on a singly linked list; total 11-batch wall time drops from `1m 48s` to `1m 03s`.
2. **Stage 2 — VFS + `ramfs` hash tables + doubly linked lists (`8c86b4b`, [fs/ramfs/ramfs.c](../../fs/ramfs/ramfs.c))**: both `struct dentry` (`128 B`) and `struct ramfs_node` (`256 B`) stay in their original slab size classes with zero per-node bloat; every lookup and mutation path reaches $O(1)$, accelerating `lookup_miss`, `create`, `unlink`, and `rename` by **`685×–1,231×` over baseline** (**`397×–550×`** over Stage 1), cutting 65,536-entry build time from `42.36 s` to **`0.35 s`** (**`122.7×`**), and cutting full 11-batch wall time from `1m 48s` down to **`12 s`** — all for **`+1,032 kB`** peak extra RAM (`+512 kB` per 65,536-bucket dynamic table + `+8 kB` static footprint, or **`+16.1 B/entry`**, `3.67%` of dataset memory), with both tables shrinking back to 256 static buckets on teardown (`retained_kb = 0`).

## Running

### Inspecting the dataset

```sh
make -s -f benchmarks/Makefile BENCH=dentry host
./build/benchmarks/dentry/host/dentry_bench --dump-dataset
```

### Minux on QEMU (x86-64 or RISC-V)

Set up the toolchain per the [build guide](../../docs/BUILD.md) and run from the repository root. The `check` target boots QEMU headlessly, runs `/bin/dentry_bench` from `minux$`, powers off cleanly, saves the serial log, and validates all workload samples, IQR dispersion, and `/proc/meminfo` snapshots with [summarize.py](summarize.py).

```sh
# Smoke check (1 warm-up + 1 measured batch)
make -s -f benchmarks/Makefile BENCH=dentry SMOKE=1 check
make -s -f benchmarks/Makefile BENCH=dentry ARCH=riscv SMOKE=1 check

# Full run (1 warm-up + 11 measured batches, default 65536 entries)
make -s -f benchmarks/Makefile BENCH=dentry check
make -s -f benchmarks/Makefile BENCH=dentry ARCH=riscv check

# Optional size override (64 .. 65536 entries)
make -s -f benchmarks/Makefile BENCH=dentry DENTRIES=16384 check
```

Smoke logs go to `build/benchmarks/dentry/<arch>/smoke.log`; full logs go to `build/benchmarks/dentry/<arch>/serial.log`. Compare saved logs with `--compare` (which verifies identical `dentries`, `flat_entries`, `tree_dirs`, `heap_names`, and `seed`):

```sh
python3 benchmarks/dentry/summarize.py \
    build/benchmarks/dentry/x86_64/baseline-list.log \
    --compare build/benchmarks/dentry/x86_64/ramfs-hash.log
```

You can also boot interactively (`make -f benchmarks/Makefile BENCH=dentry run`) or on real x86-64 hardware and invoke `dentry_bench`, `dentry_bench --smoke`, or `dentry_bench --dump-dataset` at the `minux$` prompt.

## Dataset, workloads, and memory metrics

### Default irregular dataset (`N = 65536`, `seed = 0x44454e5452593236`)

- **Topology**:
  - `flat/` high-fanout directory: **`49,152` direct children** (`44,152` regular files + `5,000` empty subdirectories), directly exercising tens of thousands of children attached to a single parent `dentry`.
  - `tree/` heterogeneous hierarchy: **`16,384` entries** (`1,024` subdirectories + `15,360` regular files) across depths `1–4` (`d1=170, d2=3,202, d3=5,898, d4=7,114`) with heavy-tailed directory fanouts (`min=0, p50=8, p95=52, max=149`), exercising multi-component `path_walk()` across many distinct parent dentries in a global hash table.
- **Variable filename lengths (`4–52` bytes, fitting within `VFS_PATH_MAX = 128`)**: `min=4, p50=19, p95=47, max=52`
  - **Inline names (`< 32 B`)**: `49,281` entries (`[4..8]=10,306`, `[9..19]=22,987`, `[20..31]=15,988`)
  - **Heap-allocated long names (`>= 32 B`, triggering `kmalloc`)**: `16,255` entries (`[32..41]=9,795`, `[42..52]=6,460`)
- **Five collision-stressing naming patterns**:
  - `shared_prefix` (12,920 entries sharing 17–18 byte prefixes such as `vfs_dentry_cache_`), `shared_suffix` (13,169 entries sharing suffixes such as `_config.toml`), `dotfile` (12,682 hidden entries), `segmented` (13,416 `_`/`-` segmented identifiers with extensions), and `token` (13,349 high-entropy tokens).
- **Physical slab dispersion**: All 65,536 entries are scheduled via a randomized Kahn ready-pool that interleaves `flat/` and `tree/` creations while periodically creating and randomly unlinking short/long `churn` files (cleaned up before measurement) to break sequential physical locality across kernel `128 B`, `256 B`, and `64 B` slab pages.

### Workloads

| Workload | Ops / batch | Operation and exercised path |
| --- | ---: | --- |
| `lookup_flat` | 2048 | Stratified random `fstatat(flat_fd, name, ...)` across all 49,152 direct children of `flat/`, isolating pure VFS dentry cache hits without touching `ramfs` |
| `lookup_tree` | 2048 | Stratified random `fstatat(arena_fd, rel_path, ...)` across all 16,384 nested entries (2–5 path components) in `tree/`, exercising multi-hop `path_walk()` |
| `open_close` | 1024 | Stratified random `openat(O_RDONLY)` + `close()` across the 44,152 regular files in `flat/` |
| `lookup_miss` | 512 | Shuffled `fstatat()` on 512 guaranteed-nonexistent names matching the `flat/` distribution (verifying `ENOENT`), measuring dcache miss + backing `ramfs_lookup()` |
| `create` | 256 | `openat(O_CREAT \| O_EXCL \| O_RDWR)` + `close()` for 256 new variable-length files inside the 49,152-entry `flat/` directory (timed separately from `unlink`) |
| `unlink` | 256 | Independently shuffled `unlinkat()` removing those 256 newly created files and verifying `ENOENT` |
| `rename` | 256 | Stratified random `renameat()` of 256 regular files in `flat/` to alternating `< 32 B` / `>= 32 B` target names (verifying new-name hit and old-name `ENOENT` before restoring), exercising inline/heap transitions and hash re-keying |
| `readdir` | 4 | Full sequential scans of `flat/` (`49,154` dirents including `.` and `..`) using direct `getdents64` with a static 32 KiB buffer (zero `malloc`) |

Batch 0 warms up and runs full mode, stale-name, and entry-count checks; batches 1–11 rotate execution order across the 7 drivers.

### Memory footprint accounting (`/proc/meminfo`)

All static `.bss` working buffers in user space are pre-touched before measurement (zero runtime `malloc` and zero user demand-paging during arena construction). `/proc/meminfo` is sampled via raw `open`/`read`/`close` at three checkpoints:

1. `free_before_kb`: free kernel pages before building the arena (comparing revisions under identical RAM captures static `.bss` or boot-time overhead);
2. `free_loaded_kb`: free kernel pages with all 65,536 dentries live (`dataset_kb = free_before_kb - free_loaded_kb`; the delta in `free_loaded_kb` captures total peak space overhead);
3. `free_after_kb`: free kernel pages after full teardown (verifying dentry, inode, and dynamic hash table reclamation).

## Three-stage comparison (linked lists → VFS hash → VFS + ramfs hash)

### Measurement setup

- **Revisions compared**:
  - **Baseline: linked lists (`834e0c1`)**: VFS `dentry_find_cached()` linearly scans `children` (`sizeof(struct dentry) = 112 B`, 128 B slab); `ramfs` uses a tail-less singly linked list (`sizeof(struct ramfs_node) = 256 B`, 256 B slab).
  - **Stage 1: VFS global hash only (`eb32cea`)**: dedicated [fs/dcache.c](../../fs/dcache.c) and [include/minux/hash.h](../../include/minux/hash.h) retaining `children` while indexing entries via `struct hash_node` + cached `u32 hash` (FNV-1a seeded with `parent` + avalanche mix), keeping `sizeof(struct dentry) = 128 B`; 256 static buckets doubling via `kzalloc` to 65,536 buckets (`512 KiB`) at peak load and shrinking back to 256 on teardown; `ramfs` unchanged.
  - **Stage 2: VFS + `ramfs` global hash tables (`8c86b4b`)**: upgrades [fs/ramfs/ramfs.c](../../fs/ramfs/ramfs.c) to a doubly linked `children` list (`list_head`) + shared global hash table (256 static buckets doubling to 65,536 buckets / `512 KiB` and shrinking back to 256 on teardown), reusing dir/file and inline/heap-name storage via unions to preserve `_Static_assert(sizeof(struct ramfs_node) == 256)` with zero slab bloat.
- **Host & guest**: same arm64 macOS 15.7.4 host, single-core x86-64 QEMU 11.1.3 TCG (`q35`, `256M`, `-smp 1`, OVMF, USB boot, no NIC), 4 KiB pages, 100 Hz, HPET monotonic clock, Apple Clang 17.0.0 (`-O2`) + Zig linker. All three runs use the identical `dentry_bench.c` source, 65,536-entry dataset, and 11-batch workflow. Stage 2 raw log is archived at `build/benchmarks/dentry/x86_64/ramfs-hash.log`.

### Core speedup summary (65,536-entry irregular dataset, 11-batch median, `ns/op`)

| Workload | Linked lists (`834e0c1`) | VFS hash only (`eb32cea`) | VFS + ramfs hash (`8c86b4b`) | vs. baseline | vs. VFS-only | Final IQR |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `lookup_flat` | 197,549.8 | 2,368.2 | **2,456.1** | **80.43×** | 0.96× | **1.7%** |
| `lookup_tree` | 5,163.6 | 3,240.7 | **3,298.8** | **1.57×** | 0.98× | **2.4%** |
| `open_close` | 195,050.8 | 3,002.9 | **3,165.0** | **61.63×** | 0.95× | **2.0%** |
| `lookup_miss` | 2,014,142.6 | 900,902.3 | **1,636.7** | **1,230.60×** | **550.43×** | **7.2%** |
| `create` | 2,915,910.2 | 1,691,093.8 | **4,257.8** | **684.84×** | **397.17×** | **4.4%** |
| `unlink` | 2,009,578.1 | 841,914.1 | **2,019.5** | **995.07×** | **416.89×** | **2.9%** |
| `rename` | 3,645,871.1 | 2,013,898.4 | **3,886.7** | **938.03×** | **518.15×** | **4.1%** |
| `readdir` | 60,754,750.0 | 58,778,500.0 | **58,276,000.0** | **1.04×** | 1.01× | 7.4% |
| `build` (ms) | 42,359.5 | 23,942.3 | **345.3** | **122.69×** | **69.34×** | — |
| `teardown` (ms) | 1,302.3 | 1,171.9 | **168.9** | **7.71×** | **6.94×** | — |

### Memory footprint progression (`/proc/meminfo`, `kB`)

| Metric | Linked lists (`834e0c1`) | VFS hash only (`eb32cea`) | VFS + ramfs hash (`8c86b4b`) | Total delta vs. baseline | Notes |
| :--- | ---: | ---: | ---: | ---: | :--- |
| `total_kb` | `207,320` | `207,312` | `207,312` | `-8` | Static kernel code + initial 256-bucket arrays add 2 pages (8 kB) |
| `free_before_kb` | `196,708` | `196,700` | `196,700` | `-8` | Fixed pre-load overhead: `+8 kB` |
| `dataset_kb` | `28,124` | `28,636` (`+512`) | **`29,148`** (`+1,024`) | **`+1,024`** | Zero slab class increase for `dentry` (`128 B`) or `ramfs_node` (`256 B`); each 65,536-bucket dynamic table costs exactly `512 kB` |
| `free_loaded_kb` | `168,584` | `168,064` (`-520`) | **`167,552`** | **`-1,032`** | Total peak extra RAM: **`+1,032 kB`** (**`+16.1 B/entry`**, `3.67%` of dataset memory) |
| `free_after_kb` | `196,708` | `196,700` | `196,700` | `-8` | Both dynamic tables shrink back to 256 buckets and free 100% of dynamic RAM (`retained_kb = 0`) |

### VFS + ramfs hash breakdown (`8c86b4b`, 11 batches, `ns/op`)

| Workload | Median | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
| :--- | ---: | --- | --- | ---: | ---: |
| `lookup_flat` | **2,456.1** | [2,429.2, 2,472.2] | [2,393.1, 2,589.8] | 1.7% | 8.0% |
| `lookup_tree` | **3,298.8** | [3,266.1, 3,345.7] | [3,232.4, 3,357.4] | 2.4% | 3.8% |
| `open_close` | **3,165.0** | [3,128.9, 3,193.4] | [3,101.6, 3,217.8] | 2.0% | 3.7% |
| `lookup_miss` | **1,636.7** | [1,582.0, 1,699.2] | [1,556.6, 1,793.0] | 7.2% | 14.4% |
| `create` | **4,257.8** | [4,179.7, 4,367.2] | [4,148.4, 4,535.2] | 4.4% | 9.1% |
| `unlink` | **2,019.5** | [1,992.2, 2,050.8] | [1,968.8, 2,250.0] | 2.9% | 13.9% |
| `rename` | **3,886.7** | [3,824.2, 3,984.4] | [3,796.9, 4,293.0] | 4.1% | 12.8% |
| `readdir` | **58,276,000.0** | [57,854,500.0, 62,191,000.0] | [56,653,000.0, 92,978,250.0] | 7.4% | 62.3% |

### VFS-only hash breakdown (`eb32cea`, 11 batches, `ns/op`)

| Workload | Median | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
| :--- | ---: | --- | --- | ---: | ---: |
| `lookup_flat` | **2,368.2** | [2,360.8, 2,395.5] | [2,353.0, 2,704.6] | 1.5% | 14.8% |
| `lookup_tree` | **3,240.7** | [3,222.2, 3,269.0] | [3,204.1, 3,312.0] | 1.4% | 3.3% |
| `open_close` | **3,002.9** | [2,971.7, 3,021.5] | [2,957.0, 3,080.1] | 1.7% | 4.1% |
| `lookup_miss` | **900,902.3** | [829,220.7, 927,812.5] | [784,523.4, 974,007.8] | 10.9% | 21.0% |
| `create` | **1,691,093.8** | [1,559,558.6, 1,856,082.0] | [1,468,687.5, 1,977,398.4] | 17.5% | 30.1% |
| `unlink` | **841,914.1** | [727,453.1, 900,074.2] | [630,171.9, 938,531.2] | 20.5% | 36.6% |
| `rename` | **2,013,898.4** | [1,852,113.3, 2,326,718.8] | [1,622,800.8, 2,346,132.8] | 23.6% | 35.9% |
| `readdir` | **58,778,500.0** | [58,245,250.0, 58,869,500.0] | [56,084,500.0, 65,313,000.0] | 1.1% | 15.7% |

### Linked-list baseline breakdown (`834e0c1`, 11 batches, `ns/op`)

| Workload | Median | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
| :--- | ---: | --- | --- | ---: | ---: |
| `lookup_flat` | **197,549.8** | [190,945.3, 201,423.8] | [188,123.0, 244,246.1] | 5.3% | 28.4% |
| `lookup_tree` | **5,163.6** | [5,087.4, 5,234.9] | [4,994.6, 5,287.6] | 2.9% | 5.7% |
| `open_close` | **195,050.8** | [191,261.7, 203,689.5] | [187,314.5, 214,274.4] | 6.4% | 13.8% |
| `lookup_miss` | **2,014,142.6** | [1,775,252.0, 2,118,494.1] | [1,581,929.7, 2,276,320.3] | 17.0% | 34.5% |
| `create` | **2,915,910.2** | [2,793,152.3, 3,116,355.5] | [2,599,418.0, 3,251,472.7] | 11.1% | 22.4% |
| `unlink` | **2,009,578.1** | [1,812,937.5, 2,156,156.2] | [1,605,117.2, 2,285,066.4] | 17.1% | 33.8% |
| `rename` | **3,645,871.1** | [3,202,554.7, 3,766,710.9] | [3,027,648.4, 3,909,519.5] | 15.5% | 24.2% |
| `readdir` | **60,754,750.0** | [59,512,500.0, 61,619,750.0] | [57,898,500.0, 64,127,250.0] | 3.5% | 10.3% |

### Analysis

1. **Clean layered attribution across VFS and `ramfs`**:
   - **VFS hash only (`eb32cea`)** eliminated the $O(N)$ dcache scan on cache-hit lookups (`lookup_flat` `197.5 → 2.37 µs`, **83.4×**; `open_close` `195.1 → 3.00 µs`, **65.0×**) and shaved `1.1–1.6 ms/op` off miss and mutation paths (`1.72×–2.39×`).
   - **Adding the `ramfs` hash table + doubly linked list (`8c86b4b`)** removes the entire remaining $O(N)$ backend bottleneck: `lookup_miss` drops from `0.90 ms` to **`1.64 µs`** (**`1,230.6×`** over baseline; faster than a positive `fstatat` because `ENOENT` skips `stat` formatting and copying 144 B to user space), `unlink` drops to **`2.02 µs`** (**`995.1×`**), `rename` to **`3.89 µs`** (**`938.0×`**), and `create` to **`4.26 µs`** (**`684.8×`**), while collapsing their IQRs from `10.9%–23.6%` down to **`2.9%–7.2%`**.
   - Full 65,536-entry arena construction drops from `42.36 s` → `23.94 s` → **`0.345 s`** (`5.27 µs/entry`, **`122.7×`**), and teardown drops from `1.30 s` to **`0.169 s`** (**`7.71×`**).
2. **`readdir` stays regression-free**:
   - `readdir` remains steady (`60.8 → 58.8 → 58.3 ms`, **1.04×**), confirming that retaining `children` doubly linked lists in both layers preserves sequential iteration. The remaining `~58 ms` reflects `ramfs_iterate()` restarting from the list head on each 32 KiB `getdents64` chunk (~70 chunks) to skip `cookie < ctx->pos`, an orthogonal optimization if large-directory `ls` is ever targeted.
3. **High-efficiency space-for-time trade-off**:
   - Because `struct dentry` (`128 B`) and `struct ramfs_node` (`256 B`, using unions for dir/file and inline/heap-name fields) both stay within their original slab classes, **per-object memory overhead is zero**.
   - Total peak extra RAM across both layers is **`+1,032 kB`** (two 65,536-bucket dynamic arrays × `512 kB` + `8 kB` static footprint, or **`+16.1 B/entry`** — **`3.67%`** of the 28 MiB dataset), and both tables shrink back to 256 static buckets with zero retained memory upon teardown (`retained_kb = 0`).
