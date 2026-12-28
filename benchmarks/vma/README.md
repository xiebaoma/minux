# VMA lookup and updates

English | [简体中文](README.zh-CN.md)

[vma_bench.c](vma_bench.c) is a portable user-space benchmark built exclusively on standard POSIX interfaces (`mmap`, `munmap`, `fork`, `waitpid`, `getrusage`, `clock_gettime`). The same source file compiles and runs directly on Minux (`x86_64` and `riscv`), macOS, and Linux.

The program embeds a fixed-seed (`0x564d415f32303236`) SplitMix64 generator that deterministically builds **a single large, irregular, strictly non-overlapping VMA dataset** (default `32768` VMAs; configurable up to `65536` via `--vmas N`). On systems that expose `/proc/<pid>/maps` (Minux and Linux), warm-up and teardown phases verify every VMA interval against the kernel's live map. On Minux, `getrusage(RUSAGE_CHILDREN)` (`MINUX_RUSAGE_BASE`) additionally records kernel `mm_dup` and `mm_destroy` phase latencies during `fork`.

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

Smoke logs go to `build/benchmarks/vma/<arch>/smoke.log`; full logs go to `build/benchmarks/vma/<arch>/serial.log`. When comparing the linked list against an augmented AVL tree, save the baseline log and run `--compare` (which verifies identical `vmas`, `span_pages`, and `seed`):

```sh
cp build/benchmarks/vma/x86_64/serial.log build/benchmarks/vma/x86_64/baseline-list.log
# After switching to the augmented AVL tree and re-running check:
python3 benchmarks/vma/summarize.py build/benchmarks/vma/x86_64/baseline-list.log --compare build/benchmarks/vma/x86_64/serial.log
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

## Linked-list baseline (before augmented AVL tree)

### Test setup

- **Minux linked-list baseline**: branch `vma` (`mm->vmas` sorted doubly linked list), arm64 macOS 15.7.4 host, single-core x86-64 QEMU 11.1.3 TCG (`q35`, `256M`, default CPU, OVMF, USB boot, no NIC), 4 KiB pages, 100 Hz, HPET monotonic clock, Apple Clang 17.0.0 (`-O2`) + Zig linker. Raw serial log saved at `build/benchmarks/vma/x86_64/baseline-list.log`.
- **macOS reference**: native execution on the same arm64 macOS 15.7.4 host over the exact same 32,768-VMA dataset (XNU kernel, 16 KiB pages, single-batch smoke reference saved at `build/benchmarks/vma/host/macos-smoke-ref.log`).

### Minux x86-64 QEMU linked-list baseline (32,768 irregular VMAs, 11 batches, `ns/op`)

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

#### Baseline and dispersion findings

1. **Severe random pointer-chasing penalty**: 32,768 VMA nodes occupy ~529 slab pages (~2.12 MiB). After shuffled insertion, traversing the linked list in address order jumps across hundreds of slab pages: single lookups (`find_gap`/`fault`/`map_hint`) take **290–464 µs/op**, while `unmap` and `split` take **590–910 µs/op** (~1 ms/op) because `mm_munmap()` walks `mm->vmas` twice.
2. **Bimodal physical-locality sensitivity (34%–42% IQR)**: The 11 batches split cleanly in lockstep across every parent-traversing workload: batches `{1, 7, 8, 10, 11}` cluster tightly at the lower tier (`find_gap` 289–295 µs, `unmap` 588–605 µs, `mm_dup` 2.99–3.05 ms — only 2%–3% spread within the tier), while batches `{2, 3, 4, 5, 6, 9}` jump ~1.55× in unison (`find_gap` 450–520 µs, `unmap` 906–1,017 µs, `mm_dup` 3.38–3.46 ms). Meanwhile `mm_destroy` (freeing the child's freshly allocated list) stays flat at `4.29 ms` (**1.0% IQR**). At 2.12 MiB, the 529 parent slab pages straddle a single x86-64 2 MiB direct-map page / QEMU SoftMMU TLB boundary, making linear list walks sensitive to buddy physical page scattering. An augmented AVL tree visits only ~15 nodes per operation, which should sharply reduce both median latency and locality-induced dispersion.

### macOS arm64 native reference (same 32,768 irregular VMAs, single-batch smoke `ns/op`)

| `find_gap` | `fault` | `map_auto` | `map_hint` | `unmap` | `split` | `fork` |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 404 | 2,613 | 289 | 165,367 | 48,809 | 57,035 | 2,642,400,400 |

- Pure lookups (`find_gap` 404 ns, `fault` 2.61 µs) show XNU's $O(\log N)$ red-black tree, while XNU's fragmented hole-list maintenance and `vm_map_fork` degrade heavily at 32,768 fragmented VMAs (2.64 s per `fork`). Use the same-configuration Minux x86-64 QEMU linked-list log (`baseline-list.log`) as the primary reference when evaluating Minux's augmented AVL tree.
