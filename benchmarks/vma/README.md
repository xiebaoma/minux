# VMA lookup and updates

English | [简体中文](README.zh-CN.md)

[vma_bench.c](vma_bench.c) is a portable user-space benchmark built exclusively on standard POSIX interfaces (`mmap`, `munmap`, `fork`, `waitpid`, `getrusage`, `clock_gettime`). The same source file compiles and runs directly on Minux (`x86_64` and `riscv`), macOS, and Linux.

The program embeds a fixed-seed (`0x564d415f32303236`) SplitMix64 generator that deterministically builds **a single large, irregular, strictly non-overlapping VMA dataset** (default `32768` VMAs; configurable up to `65536` via `--vmas N`). On systems that expose `/proc/<pid>/maps` (Minux and Linux), warm-up and teardown phases verify every VMA interval against the kernel's live map. On Minux, `getrusage(RUSAGE_CHILDREN)` (`MINUX_RUSAGE_BASE`) additionally records kernel `mm_dup` and `mm_destroy` phase latencies during `fork`.

On the `32,768`-VMA irregular shuffled dataset, replacing Minux's address-sorted doubly linked list (`e1aa987`) with an **augmented AVL tree** (`6fa9bce`, tracking `height`, `min_start`, `max_end`, and subtree `max_gap`) yields **67×–722× speedups** across all lookup and update workloads, cuts full 11-batch wall time from **2m 03s to under 10s**, and collapses core IQR dispersion from **34%–42% down to 1.8%–10.1%**.

## Running

### Inspecting the dataset

```sh
make -s -f benchmarks/Makefile BENCH=vma host
./build/benchmarks/vma/host/vma_bench --dump-dataset
```

### Minux on QEMU (x86-64 or RISC-V)

Set up the toolchain per the [build guide](../../docs/BUILD.md) and run from the repository root. The `check` target boots QEMU headlessly, runs `/bin/vma_bench` from `minux$`, powers off cleanly, saves the serial log, and validates all samples and dispersion metrics with [summarize.py](summarize.py).

```sh
# Smoke check (1 warm-up + 1 measured batch)
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv SMOKE=1 check

# Full run (1 warm-up + 11 measured batches, default 32768 VMAs)
make -s -f benchmarks/Makefile BENCH=vma check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv check

# Optional size override (up to 65536 VMAs)
make -s -f benchmarks/Makefile BENCH=vma VMAS=65536 check
```

Smoke logs go to `build/benchmarks/vma/<arch>/smoke.log`; full logs go to `build/benchmarks/vma/<arch>/serial.log`. Compare two saved logs with `--compare` (which verifies identical `vmas`, `span_pages`, and `seed`):

```sh
python3 benchmarks/vma/summarize.py build/benchmarks/vma/x86_64/baseline-list.log --compare build/benchmarks/vma/x86_64/avl.log
```

You can also boot interactively (`make -f benchmarks/Makefile BENCH=vma run`) or on real x86-64 hardware and invoke `vma_bench`, `vma_bench --smoke`, or `vma_bench --dump-dataset` at the `minux$` prompt.

### macOS and Linux (native host)

```sh
make -s -f benchmarks/Makefile BENCH=vma host
./build/benchmarks/vma/host/vma_bench --smoke
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check-host
make -s -f benchmarks/Makefile BENCH=vma check-host
```

(`macos` and `linux` targets are also provided as aliases alongside `host`. On Linux, the default `32768` VMAs fits well below the default `vm.max_map_count = 65530` with no sysctl changes.)

## Dataset and workloads

### Default irregular dataset (`N = 32768`, `seed = 0x564d415f32303236`)

The dataset stores page-relative non-overlapping intervals `(start_page, len_pages)`. At runtime, the benchmark reserves and immediately unmaps a clean virtual window to obtain a safe base address `base`, then inserts all `N` VMAs in a **seeded shuffled order `insert_order[]`** at `base + start_page * page_size`:

- **Total virtual span**: `1,147,712` pages (~**4,483 MiB / 4.38 GiB** with 4 KiB pages; ~**17,933 MiB / 17.5 GiB** with 16 KiB pages; all unpopulated so zero data-page RAM is consumed).
- **Heterogeneous VMA lengths (1–256 pages)**: `min=1, p50=7, p95=86, max=256`
  - `[1..2]`: 5,019; `[3..8]`: 14,638; `[9..32]`: 8,185; `[33..96]`: 3,901; `[97..256]`: 1,025 (27,749 splittable VMAs with `len >= 3` pages).
- **Heavy-tailed fragmented gaps (1–512 pages)**: `min=1, p50=2, p95=67, max=512`
  - `[1..2]`: 17,929; `[3..7]`: 8,213; `[8..31]`: 4,315; `[32..127]`: 1,820; `[128..512]`: 491 (14,839 gaps with `gap >= 3` pages eligible for isolated `map_hint`).
- **Strictly non-overlapping and non-merging**: Every pair of adjacent VMAs is separated by at least 1 unmapped page, and random-order insertion produces realistic scattered slab memory and non-monotonic tree shapes.

### Workloads

| Workload | Ops / batch | Operation |
| --- | ---: | --- |
| `find_gap` | 4096 | Stratified across all 32,768 gaps; `munmap` a random page inside each selected unmapped gap (POSIX no-op), isolating syscall + `find_vma()` lookup. |
| `fault` | 256 | Stratified across all 32,768 VMAs; first-touch write to a random page inside each selected VMA, then restore its original unpopulated VMA outside the timer. |
| `map_auto` | 256 | Unhinted `mmap(NULL, req_pages * page_size, ...)` over a shuffled mix of `{16, 32, 64, 128, 256, 384, 512, 600}` pages (alternating `PROT_READ` / `PROT_READ \| PROT_WRITE` to prevent merging), exercising both scattered interior medium/large gaps and full-arena pruning (`600 > 512`). |
| `map_hint` | 256 | Stratified across the 14,839 gaps with `>= 3` pages; map `1–4` random pages at an interior offset leaving at least 1 unmapped guard page on each side. |
| `unmap` | 256 | Remove the standalone variable-length mappings inserted by `map_hint`, timed separately. |
| `split` | 256 | Stratified across the 27,749 VMAs with `>= 3` pages; `munmap` a random interior page to split each VMA in two, then restore the original VMA outside the timer. |
| `fork` | 10 | `fork()` + immediate child `_exit(0)` + `waitpid()` with all 32,768 unpopulated heterogeneous VMAs. On Minux, kernel `mm_dup` and `mm_destroy` times are also collected via `getrusage`. |

Every batch rebuilds the arena in the same shuffled `insert_order[]` and tears it down at batch end. Batch 0 warms up and verifies all 32,768 `[start, end)` ranges via `/proc/<pid>/maps`; batches 1–11 rotate driver order.

## Linked list vs. augmented AVL tree

### Test setup

- **Kernels compared**: doubly linked list baseline `e1aa987` (`sizeof(struct vm_area_struct) = 48 B`, 64 B slab class) vs. augmented AVL tree `6fa9bce` (`sizeof(struct vm_area_struct) = 80 B`, 128 B slab class).
- **Environment**: arm64 macOS 15.7.4 host, single-core x86-64 QEMU 11.1.3 TCG (`q35`, `256M`, default CPU, OVMF, USB boot, no NIC), 4 KiB pages, 100 Hz, HPET monotonic clock, Apple Clang 17.0.0 (`-O2`) + Zig linker. Identical `vma_bench` binary, dataset, and 11-batch methodology across both runs. Raw serial logs saved at `build/benchmarks/vma/x86_64/baseline-list.log` and `build/benchmarks/vma/x86_64/avl.log`.
- **macOS reference**: native execution on the same arm64 macOS 15.7.4 host over the exact same 32,768-VMA dataset (XNU kernel, 16 KiB pages, single-batch smoke reference saved at `build/benchmarks/vma/host/macos-smoke-ref.log`).

### Summary comparison (32,768 irregular VMAs, 11-batch median, `ns/op`)

| Workload | Linked list (`e1aa987`) | Augmented AVL (`6fa9bce`) | Speedup | List IQR | AVL IQR |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `find_gap` | 449,823.2 | **623.3** | **721.69×** | 42.4% | **3.1%** |
| `fault` | 463,675.8 | **6,886.7** | **67.33×** | 41.5% | **1.8%** |
| `map_auto` | 273,796.9 | **1,675.8** | **163.38×** | 34.3% | **7.0%** |
| `map_hint` | 463,066.4 | **1,203.1** | **384.89×** | 36.2% | **10.1%** |
| `unmap` | 905,613.3 | **2,226.6** | **406.73×** | 36.2% | **3.0%** |
| `split` | 910,230.5 | **2,144.5** | **424.44×** | 36.2% | **4.4%** |
| `fork` | 9,937,300.0 | **9,556,300.0** | **1.04×** | 12.6% | **1.7%** |
| `mm_dup` | 3,380,200.0 | **4,400,800.0** | 0.77× | 12.8% | **5.9%** |
| `mm_destroy` | 4,293,100.0 | **5,033,700.0** | 0.85× | 1.0% | **1.3%** |

### Augmented AVL tree breakdown (`6fa9bce`, 11 batches, `ns/op`)

| Workload | Median | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
| :--- | ---: | --- | --- | ---: | ---: |
| `find_gap` | **623.3** | [616.9, 636.2] | [586.2, 653.8] | 3.1% | 10.8% |
| `fault` | **6,886.7** | [6,828.1, 6,949.2] | [6,710.9, 7,125.0] | 1.8% | 6.0% |
| `map_auto` | **1,675.8** | [1,617.2, 1,734.4] | [1,523.4, 1,773.4] | 7.0% | 14.9% |
| `map_hint` | **1,203.1** | [1,175.8, 1,296.9] | [1,078.1, 1,335.9] | 10.1% | 21.4% |
| `unmap` | **2,226.6** | [2,191.4, 2,257.8] | [2,007.8, 2,261.7] | 3.0% | 11.4% |
| `split` | **2,144.5** | [2,078.1, 2,171.9] | [2,054.7, 2,238.3] | 4.4% | 8.6% |
| `fork` | **9,556,300** | [9,485,300, 9,649,000] | [9,402,000, 9,734,300] | 1.7% | 3.5% |
| `mm_dup` | **4,400,800** | [4,314,200, 4,573,100] | [4,301,700, 4,638,500] | 5.9% | 7.7% |
| `mm_destroy` | **5,033,700** | [4,998,500, 5,066,100] | [4,964,800, 5,151,300] | 1.3% | 3.7% |

### Linked-list baseline breakdown (`e1aa987`, 11 batches, `ns/op`)

| Workload | Median | `[p25, p75]` | `[min, max]` | `iqr_pct` | `span_pct` |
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

### Analysis

1. **Order-of-magnitude $O(N) \to O(\log N)$ gains**:
   - `find_gap` drops from `449.8 µs` to **`0.62 µs`** (**721.7×**), `fault` drops from `463.7 µs` to **`6.89 µs`** (**67.3×**), `map_auto` leverages subtree `max_gap` pruning to drop from `273.8 µs` to **`1.68 µs`** (**163.4×**), and `map_hint` / `unmap` / `split` all fall into **`1.20–2.23 µs`** (**385×–424×**).
   - Even comparing conservative extremes (slowest AVL batch vs. fastest linked-list batch), speedups remain **42×–442×** across all six lookup and update workloads.
2. **Elimination of bimodal physical-locality dispersion**:
   - The linked list traversed ~529 scattered slab pages (2.12 MiB), straddling a 2 MiB direct-map page / QEMU SoftMMU TLB boundary and causing lockstep bimodal swings (`290 µs` vs. `480 µs`, 34%–42% IQR).
   - The augmented AVL tree touches only ~15 nodes per operation, removing that TLB sensitivity and reducing IQR to **`1.8%–10.1%`** (`find_gap` 3.1%, `fault` 1.8%, `unmap` 3.0%, `split` 4.4%, `fork` 1.7%).
3. **`fork` vs. larger VMA node size**:
   - Adding tree links, height, and augmented subtree bounds expands `struct vm_area_struct` from 48 B (64 B slab class, ~529 pages) to 80 B (128 B slab class, ~1,058 pages). Although `vma_clone_tree()` clones the tree shape directly in $O(N)$ without rotations, allocating and freeing twice as many slab pages raises `mm_dup` by 30.2% (`3.38 → 4.40 ms`) and `mm_destroy` by 17.3% (`4.29 → 5.03 ms`).
   - End-to-end **`fork` is still 1.04× faster** (`9.94 → 9.56 ms`, IQR 12.6% → 1.7%): before `_exit(0)`, the child takes a COW fault on its user stack (`0x7fffffff8000`, the very last VMA). On the linked list, that single fault walked all 32,768 nodes (~2.15 ms); on the AVL tree it takes microseconds, more than offsetting the heavier `mm_dup + mm_destroy`.

### macOS arm64 native reference (same 32,768 irregular VMAs, single-batch smoke `ns/op`)

| Platform | `find_gap` | `fault` | `map_auto` | `map_hint` | `unmap` | `split` | `fork` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Minux x86-64 QEMU (augmented AVL) | 623 | 6,887 | 1,676 | **1,203** | **2,227** | **2,145** | **9,556,300** |
| macOS arm64 native (XNU, 16 KiB pages) | **404** | **2,613** | **289** | 165,367 | 48,809 | 57,035 | 2,642,400,400 |

- With the augmented AVL tree, Minux under pure-software QEMU TCG reaches `623 ns` on `find_gap` (within 1.5× of native Apple Silicon macOS at `404 ns`), and beats native macOS by **22×–276×** on fragmented `map_hint`, `unmap`, `split`, and `fork`.
