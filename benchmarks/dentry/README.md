# VFS dentry lookup and directory updates

English | [简体中文](README.zh-CN.md)

[dentry_bench.c](dentry_bench.c) is a portable user-space benchmark with a strict user/kernel boundary: without any kernel probe patches, it invokes kernel syscall interfaces directly (`openat`, `fstatat`, `mkdirat`, `unlinkat`, `renameat`, `getdents64`) alongside `/proc/meminfo` to measure VFS dentry cache lookup, open/close, create, unlink, rename, sequential directory traversal, and kernel memory overhead. The same source file compiles and runs directly on Minux (`x86_64` and `riscv`), macOS, and Linux.

The program embeds a fixed-seed (`0x44454e5452593236`) SplitMix64 generator that deterministically builds **a single large, highly dispersed dentry dataset** under `/tmp` (backed by `ramfs` on Minux; default `65536` entries, configurable from `64` to `65536` via `--dentries N`). It combines **a 49,152-entry high-fanout directory (`flat/`)** with **a 16,384-entry multi-level directory tree (`tree/`, 1,024 subdirectories across depths 1–4 with heavy-tailed fanout)**, spans 4–52 byte filenames (covering both `< 32 B` inline `dentry->iname` storage and `>= 32 B` heap-allocated names) across 5 collision-prone naming patterns, and interleaves randomized topological insertion with temporary `churn` file allocations/unlinks to fragment kernel slab pages realistically.

On the `65,536`-entry irregular shuffled dataset, modifying only the VFS layer (leaving `ramfs` untouched) to replace linear per-directory `children` scanning (`834e0c1`) with a **global dynamically resized hash table while keeping the `children` list** (`eb32cea`, [fs/dcache.c](../../fs/dcache.c), [include/minux/hash.h](../../include/minux/hash.h), keeping `struct dentry` within the 128 B slab class) delivers:
- **`83.4×` (`lookup_flat`) and `65.0×` (`open_close`) speedups** on pure VFS cache-hit paths, with core IQR collapsing from `5.3%–6.4%` down to **`1.4%–1.7%`**;
- **`1.72×–2.39×` speedups** on `lookup_miss`, `create`, `unlink`, and `rename` even with `ramfs`'s untouched singly-linked list, cutting arena build time from `42.36 s` to `23.94 s` (`1.77×`) and full 11-batch wall time from `1m 48s` to `1m 03s`;
- Only **`+520 kB`** peak extra RAM (`+512 kB` for the 65,536-bucket dynamic hash table + `+8 kB` static kernel overhead, or **`+8.1 B/dentry`** — under `1.9%` of the dataset footprint), with automatic shrink-back to the 256-bucket static table and full reclamation upon teardown (`retained_kb = 0`).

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

Smoke logs go to `build/benchmarks/dentry/<arch>/smoke.log`; full logs go to `build/benchmarks/dentry/<arch>/serial.log`. Compare baseline and optimized runs with `--compare` (which verifies identical `dentries`, `flat_entries`, `tree_dirs`, `heap_names`, and `seed`):

```sh
python3 benchmarks/dentry/summarize.py \
    build/benchmarks/dentry/x86_64/baseline-list.log \
    --compare build/benchmarks/dentry/x86_64/hash.log
```

You can also boot interactively (`make -f benchmarks/Makefile BENCH=dentry run`) or on real x86-64 hardware and invoke `dentry_bench`, `dentry_bench --smoke`, or `dentry_bench --dump-dataset` at the `minux$` prompt.

## Dataset, workloads, and memory metrics

### Default irregular dataset (`N = 65536`, `seed = 0x44454e5452593236`)

- **Topology**:
  - `flat/` high-fanout directory: **`49,152` direct children** (`44,152` regular files + `5,000` empty subdirectories), directly exercising tens of thousands of children attached to a single parent `dentry`.
  - `tree/` heterogeneous hierarchy: **`16,384` entries** (`1,024` subdirectories + `15,360` regular files) across depths `1–4` (`d1=170, d2=3,202, d3=5,898, d4=7,114`) with heavy-tailed directory fanouts (`min=0, p50=8, p95=52, max=149`), exercising multi-component `path_walk()` across many distinct parent dentries in a global dentry hash table.
- **Variable filename lengths (`4–52` bytes, fitting within `VFS_PATH_MAX = 128`)**: `min=4, p50=19, p95=47, max=52`
  - **Inline names (`< 32 B`, stored in `dentry->iname`)**: `49,281` entries (`[4..8]=10,306`, `[9..19]=22,987`, `[20..31]=15,988`)
  - **Heap-allocated long names (`>= 32 B`, triggering `kmalloc`)**: `16,255` entries (`[32..41]=9,795`, `[42..52]=6,460`)
- **Five collision-stressing naming patterns**:
  - `shared_prefix` (12,920 entries sharing 17–18 byte prefixes such as `vfs_dentry_cache_`), `shared_suffix` (13,169 entries sharing suffixes such as `_config.toml`), `dotfile` (12,682 hidden entries), `segmented` (13,416 `_`/`-` segmented identifiers with extensions), and `token` (13,349 high-entropy tokens).
- **Physical slab dispersion**: All 65,536 entries are scheduled via a randomized Kahn ready-pool that interleaves `flat/` and `tree/` creations while periodically creating and randomly unlinking short/long `churn` files (cleaned up before measurement) to break sequential physical locality across kernel `128 B` and `64 B` slab pages.

### Workloads

| Workload | Ops / batch | Operation and exercised VFS path |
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

1. `free_before_kb`: free kernel pages before building the arena (comparing baseline vs. optimized under identical RAM captures static `.bss` or boot-time global hash table overhead);
2. `free_loaded_kb`: free kernel pages with all 65,536 dentries live (`dataset_kb = free_before_kb - free_loaded_kb`; the delta in `free_loaded_kb` between baseline and optimized kernels captures total peak space overhead);
3. `free_after_kb`: free kernel pages after full teardown (verifying dentry, inode, and dynamic hash table reclamation).

## Linked list vs. global hash table

### Measurement setup

- **Revisions compared**:
  - **Linked-list baseline (`834e0c1`)**: VFS `dentry_find_cached()` linearly scans the parent's `children` doubly linked list; `sizeof(struct dentry) = 112 B` (128 B slab class).
  - **Global dentry hash table (`eb32cea`)**: dedicated [fs/dcache.c](../../fs/dcache.c) and [include/minux/hash.h](../../include/minux/hash.h) retaining `children` while indexing entries via an intrusive `struct hash_node` and cached `u32 hash` (FNV-1a seeded with `parent` + avalanche mix); `sizeof(struct dentry) = 128 B` (stays in the 128 B slab class, enforced by `_Static_assert`). Starts with a 256-bucket static table, doubles via `kzalloc` whenever `entry_count >= 2 * bucket_count` (growing to 65,536 buckets / 512 KiB at peak load), and shrinks back to the 256-bucket static table when `entry_count` falls to 256. Backing `ramfs` is unchanged.
- **Host & guest**: same arm64 macOS 15.7.4 host, single-core x86-64 QEMU 11.1.3 TCG (`q35`, `256M`, `-smp 1`, OVMF, USB boot, no NIC), 4 KiB pages, 100 Hz, HPET monotonic clock, Apple Clang 17.0.0 (`-O2`) + Zig linker. Both runs execute the exact same `dentry_bench` source, 65,536-entry dataset, and 11-batch workflow. Raw serial logs are archived at `build/benchmarks/dentry/x86_64/baseline-list.log` and `build/benchmarks/dentry/x86_64/hash.log`.

### Core speedup summary (65,536-entry irregular dataset, 11-batch median, `ns/op`)

| Workload | Linked list (`834e0c1`) | Global hash (`eb32cea`) | Speedup | List IQR | Hash IQR |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `lookup_flat` | 197,549.8 | **2,368.2** | **83.42×** | 5.3% | **1.5%** |
| `lookup_tree` | 5,163.6 | **3,240.7** | **1.59×** | 2.9% | **1.4%** |
| `open_close` | 195,050.8 | **3,002.9** | **64.95×** | 6.4% | **1.7%** |
| `lookup_miss` | 2,014,142.6 | **900,902.3** | **2.24×** | 17.0% | **10.9%** |
| `create` | 2,915,910.2 | **1,691,093.8** | **1.72×** | 11.1% | 17.5% |
| `unlink` | 2,009,578.1 | **841,914.1** | **2.39×** | 17.1% | 20.5% |
| `rename` | 3,645,871.1 | **2,013,898.4** | **1.81×** | 15.5% | 23.6% |
| `readdir` | 60,754,750.0 | **58,778,500.0** | **1.03×** | 3.5% | **1.1%** |
| `build` (ms) | 42,359.5 | **23,942.3** | **1.77×** | — | — |
| `teardown` (ms) | 1,302.3 | **1,171.9** | **1.11×** | — | — |

### Memory footprint comparison (`/proc/meminfo`, `kB`)

| Metric | Linked list (`834e0c1`) | Global hash (`eb32cea`) | Delta | Notes |
| :--- | ---: | ---: | ---: | :--- |
| `total_kb` | `207,320` | `207,312` | `-8` | Static kernel code + 256-bucket initial table add 2 pages (8 kB) |
| `free_before_kb` | `196,708` | `196,700` | `-8` | Pre-load static/boot overhead: `+8 kB` |
| `dataset_kb` | `28,124` | `28,636` | **`+512`** | Zero slab class increase for `struct dentry` (still 128 B); `+512 kB` is exactly the 65,536-bucket dynamic hash table (`65536 × 8 B`) |
| `free_loaded_kb` | `168,584` | `168,064` | **`-520`** | Total peak space overhead: **`+520 kB`** (**`+8.1 B/dentry`**, `1.85%` of dataset memory) |
| `free_after_kb` | `196,708` | `196,700` | `-8` | Exact recovery to pre-load free RAM (`retained_kb = 0`, 512 kB table freed) |

### Global hash breakdown (`eb32cea`, 11 batches, `ns/op`)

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

1. **$O(N) \to O(1)$ leap on pure VFS cache-hit paths**:
   - In the 49,152-entry `flat/` directory, `lookup_flat` drops from `197.5 µs` to **`2.37 µs`** (**83.42×**) and `open_close` drops from `195.1 µs` to **`3.00 µs`** (**64.95×**), leaving syscall entry/exit, user path copy, and `stat`/file setup as the dominant cost.
   - Multi-hop `lookup_tree` (2–5 components across 1,024 heavy-tailed directories) improves from `5.16 µs` to **`3.24 µs`** (**1.59×**); relative to 1-hop `lookup_flat` (`2.37 µs`), each additional path component costs only ~`280 ns` via the global hash table, and IQR drops to **`1.4%–1.7%`** across all three pure hit workloads.
2. **Miss and mutation speedups vs. remaining `ramfs` bottleneck**:
   - Even without touching `ramfs`, `lookup_miss` (`2.01 → 0.90 ms`, **2.24×**), `unlink` (`2.01 → 0.84 ms`, **2.39×**), `create` (`2.92 → 1.69 ms`, **1.72×**), and `rename` (`3.65 → 2.01 ms`, **1.81×**) save `1.11–1.63 ms/op` by eliminating both the 49,152-entry VFS scan and the cache/QEMU SoftMMU TLB thrashing from walking 6.3 MiB of scattered dentry slabs ahead of `ramfs`.
   - The remaining `0.84–2.01 ms/op` comes purely from `ramfs`'s tail-less singly-linked list (`find_child`, `add_child`, `detach_child`), cleanly isolating where future filesystem-layer gains would come from.
3. **Preserved list iteration at minimal space cost**:
   - `readdir` remains steady (`60.8 → 58.8 ms`, **1.03×**, IQR `1.1%`), confirming zero regression for sequential listing.
   - Fitting `hash_node` (16 B) and `u32 hash` (4 B) inside `sizeof(struct dentry) <= 128 B` avoids any slab size-class jump; the entire peak space overhead is **`+520 kB`** (`+512 kB` for the 65,536-bucket array + `+8 kB` static footprint, or **`+8.1 B/dentry`**, `< 1.9%` of dataset RAM), and the 512 kB bucket array is automatically released upon teardown (`retained_kb = 0`).
