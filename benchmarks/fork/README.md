# fork and page-table copy-on-write · Minux 6.0

English | [简体中文](README.zh-CN.md)

With 1 GiB prefaulted in the parent and a child that exits immediately, median `fork()`-to-`waitpid()` cycle time drops from **90.559 ms to 1.762 ms** (**51.39×** speedup). The added latency of scaling the parent's prefaulted mapping from 16 MiB to 1 GiB drops from **89.084 ms to 1.424 ms**, a **98.40%** reduction.

Where the child writes determines how many leaf page tables must be split. On a 2 MiB-aligned prefaulted region, packed writes to 1024 pages take **7.401 ms**, whereas scattering those writes across 512 page tables takes **89.901 ms**. When writing all of 1 GiB, the difference between the two releases falls within measurement variance.

## Reproducing 6.0

Set up the toolchain per the [build guide](../../docs/BUILD.md) and run the following commands from the repository root. The serial log is saved for local summarization.

```sh
mkdir -p build/benchmarks
make -s -B -f benchmarks/Makefile ARCH=x86_64 X86_QEMU_MEMORY=4G run | tee build/benchmarks/fork.log
```

At the `minux$` prompt, run each command one by one, waiting for the prompt to return after each. The first three measure full-cycle latency and kernel phases; the last two measure read-only scans and write layouts.

```sh
fork_cow_bench --fixed
fork_cow_bench --fresh
fork_cow_bench --profile
fork_read_bench --large
fork_layout_bench
poweroff
```

After shutdown, run the command below on the host to summarize per-cycle median times and page-table counters for the first three runs. The last two print medians directly to the terminal in microseconds. For the write-layout benchmark, `mode` 0–3 correspond to immediate exit, packed writes, scattered writes, and full writes, respectively.

```sh
python3 benchmarks/fork/summarize.py build/benchmarks/fork.log
```

In the summary table, `written` is the number of pages written by the child, and `dup` and `destroy` denote address-space duplication and destruction. Page-table counters are reported per cycle.

Each `layout` line prints the batch index, mode index, full-cycle nanoseconds, page-table pages freed, and data-page reference puts. Batch 0 is warm-up.

## Test setup

- Measured Minux 6.0 (`d8415cc`) against 5.1 (`72c9792`). Immediate-exit and fixed-write results use the published 5.1 baseline; read-only scan and write-layout results come from sequential supplemental runs on both releases.
- arm64 macOS, single-core x86-64 QEMU 11.1.3 TCG (q35, 4 GiB, default CPU, OVMF, USB boot, no NIC), 4 KiB pages, 100 Hz, and HPET monotonic clock. Built with Clang 17, `-O2`, and Zig 0.15.2.
- Before timing, the parent writes the first byte of every page in a private anonymous mapping. Each full cycle spans from `fork()` in the parent until `waitpid()` reaps the child, including child execution and exit. Parent verification and unmapping are outside the timed region.
- Each test runs one warm-up batch, rotates case order, and then records 11 measured batches. Within each batch we take the per-cycle mean, then report the median across batches. All table times are in **ms**; differences and speedups are computed before rounding.

## Creation and teardown

### Repeated forks on a fixed mapping

`--fixed` runs 10 cycles per batch. Brackets show the minimum and maximum batch means across all measured batches.

| Prefaulted MiB | Child pages written | 5.1 | 6.0 | Speedup |
| ---: | ---: | ---: | ---: | ---: |
| 16 | 0 | 1.475 [1.462, 1.521] | 0.339 [0.335, 0.350] | 4.36× |
| 64 | 0 | 5.701 [5.664, 5.757] | 0.435 [0.431, 0.439] | 13.11× |
| 256 | 0 | 22.866 [22.608, 28.355] | 0.676 [0.658, 0.704] | 33.83× |
| 1024 | 0 | 90.559 [89.965, 94.759] | 1.762 [1.718, 1.918] | 51.39× |
| 16 | 1024 | 7.955 [7.861, 8.084] | 7.085 [7.066, 7.161] | 1.12× |
| 64 | 1024 | 12.118 [12.079, 12.226] | 7.221 [7.191, 7.254] | 1.68× |
| 256 | 1024 | 29.239 [29.061, 30.128] | 7.627 [7.598, 7.730] | 3.83× |
| 1024 | 1024 | 97.241 [96.586, 98.055] | 9.239 [9.181, 9.359] | 10.53× |

Across all 8 cases, the slowest 6.0 batch is faster than the fastest 5.1 batch. Using conservative bounds from the sample extremes, scaling from 16 MiB to 1 GiB adds at least 88.445 ms on 5.1 and at most 1.583 ms on 6.0. Both immediate-exit improvements exceed the observed measurement variance.

At 1 GiB, the incremental cost of writing the first 1024 pages (4 MiB) over immediate exit increases from 6.682 ms to 7.477 ms, or from 6.526 µs to 7.301 µs per page. This increment includes write faults, page-table splits, data copying, and exit teardown.

### First vs. repeated forks after fresh prefault

`--fresh` creates a new mapping and prefaults it in every batch. The first fork is timed for 1 cycle; repeated forks take the mean of the following 10 cycles. Each column reports the median across 11 batches.

| Prefaulted MiB | Pages written | 5.1 first | 6.0 first | 5.1 repeat | 6.0 repeat |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 16 | 0 | 1.539 | 0.436 | 1.495 | 0.391 |
| 16 | 1024 | 8.092 | 7.191 | 7.955 | 7.113 |
| 64 | 0 | 5.847 | 0.601 | 5.788 | 0.509 |
| 64 | 1024 | 12.457 | 7.454 | 12.285 | 7.337 |
| 256 | 0 | 23.105 | 0.862 | 22.726 | 0.705 |
| 256 | 1024 | 29.586 | 7.857 | 29.451 | 7.666 |
| 1024 | 0 | 93.814 | 2.074 | 92.549 | 1.788 |
| 1024 | 1024 | 99.800 | 9.495 | 99.359 | 9.244 |

### Address-space duplication and destruction

`--profile` reads `getrusage(RUSAGE_CHILDREN)` before and after `waitpid()` and takes the delta to obtain per-child kernel statistics. First and repeated groupings match the section above. Write faults occur between duplication and destruction.

| Prefaulted MiB | Pages written | 5.1 first dup | 6.0 first dup | 5.1 first destroy | 6.0 first destroy | 5.1 repeat dup | 6.0 repeat dup | 5.1 repeat destroy | 6.0 repeat destroy |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 16 | 0 | 0.821 | 0.156 | 0.638 | 0.098 | 0.813 | 0.147 | 0.634 | 0.090 |
| 16 | 1024 | 0.825 | 0.154 | 0.762 | 0.370 | 0.820 | 0.148 | 0.753 | 0.366 |
| 64 | 0 | 3.124 | 0.185 | 2.714 | 0.125 | 3.061 | 0.171 | 2.711 | 0.115 |
| 64 | 1024 | 3.111 | 0.187 | 2.824 | 0.396 | 3.052 | 0.177 | 2.824 | 0.388 |
| 256 | 0 | 12.158 | 0.268 | 11.972 | 0.158 | 12.690 | 0.222 | 11.837 | 0.146 |
| 256 | 1024 | 12.219 | 0.287 | 11.303 | 0.430 | 12.671 | 0.230 | 11.648 | 0.416 |
| 1024 | 0 | 48.511 | 0.605 | 46.201 | 0.284 | 50.470 | 0.504 | 47.487 | 0.270 |
| 1024 | 1024 | 50.647 | 0.579 | 45.787 | 0.553 | 50.701 | 0.510 | 46.860 | 0.540 |

### Per-cycle page-table operations

The counters below are identical for first and repeated forks in every case. They include the child's code, stack, and other mappings. On 5.1, both write counts produce identical counters. On 6.0, leaf-entry operations are identical across all four sizes, while the 1 GiB case allocates one additional upper-level page table.

| Release | Prefaulted MiB | Pages written | Leaf slots scanned (dup / destroy) | Present leaf visits (dup / destroy) | Page-table pages (alloc / free) | Data-page refs (get / put) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 5.1 | 16 | 0 or 1024 | 10240 / 10239 | 8216 / 4108 | 15 / 15 | 4108 / 4108 |
| 5.1 | 64 | 0 or 1024 | 34816 / 34815 | 32792 / 16396 | 39 / 39 | 16396 / 16396 |
| 5.1 | 256 | 0 or 1024 | 133120 / 133119 | 131096 / 65548 | 135 / 135 | 65548 / 65548 |
| 5.1 | 1024 | 0 or 1024 | 526336 / 526335 | 524312 / 262156 | 520 / 520 | 262156 / 262156 |
| 6.0 | 16, 64, 256 | 0 | 0 / 1024 | 0 / 504 | 5 / 6 | 0 / 504 |
| 6.0 | 16, 64, 256 | 1024 | 0 / 4096 | 0 / 1537 | 5 / 9 | 0 / 1537 |
| 6.0 | 1024 | 0 | 0 / 1024 | 0 / 504 | 6 / 7 | 0 / 504 |
| 6.0 | 1024 | 1024 | 0 / 4096 | 0 / 1537 | 6 / 10 | 0 / 1537 |

Across all four sizes on 6.0, address-space duplication performs zero leaf-slot scans and zero per-data-page reference increments. On immediate exit, teardown still visits 504 present leaf entries: the end of the default mapping shares a 2 MiB region with the user stack, so writing to the stack in the child splits that leaf page table (PT). The fixed write to the first 1024 pages is also not 2 MiB-aligned and spans three PTs. For the 1 GiB case, the 10 page-table pages freed on exit consist of 6 upper-level tables, 1 stack PT, and 3 PTs covering the written region. Destruction counters cover only exit teardown; reference updates performed during PT splits fall outside that timing window.

## Read-only scans and write layouts

Each batch runs one child per case. The write-layout benchmark requests an explicit aligned address so it can control how many leaf page tables the writes touch.

### Read-only access to prefaulted mappings

`fork_read_bench --large` reads the first byte of every page and checks the sum. Full-cycle timing for a single pass and in-child timing for two consecutive passes are sampled in separate children. Each size runs one warm-up iteration and reports the median of 11 children.

| Prefaulted MiB | 5.1 single-pass cycle | 6.0 single-pass cycle | 5.1 pass 1 | 6.0 pass 1 | 5.1 pass 2 | 6.0 pass 2 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 0.300 | 0.304 | 0.018 | 0.018 | 0.002 | 0.002 |
| 4 | 0.606 | 0.422 | 0.070 | 0.073 | 0.005 | 0.005 |
| 16 | 1.792 | 0.673 | 0.343 | 0.309 | 0.018 | 0.018 |
| 64 | 7.801 | 2.080 | 2.212 | 1.866 | 0.068 | 0.071 |
| 256 | 32.472 | 10.380 | 9.847 | 9.714 | 4.969 | 0.348 |
| 1024 | 129.800 | 40.979 | 39.166 | 38.809 | 38.548 | 1.530 |

For both releases and all sizes, the median page-fault delta across both passes is 0. Faults are measured as the delta in minor plus major faults before and after each pass.

### Write layouts on an aligned 1 GiB mapping

The prefaulted region is 2 MiB-aligned and spans 512 leaf page tables (PTs). Each case runs one warm-up cycle followed by 11 batches with rotated order, one cycle per case per batch. Packed writes touch the first 1024 pages; scattered writes touch the first two pages of every PT. Both modify exactly 1024 data pages. Full writes touch the first byte of every 4 KiB page.

| Case | 5.1 cycle | 6.0 cycle | 6.0 page-table pages freed | 6.0 region PTs copied |
| :--- | ---: | ---: | ---: | ---: |
| Immediate exit | 90.748 | 0.640 | 7 | 0 |
| Packed write (1024 pages) | 97.377 | 7.401 | 9 | 2 |
| Scattered write (1024 pages) | 98.019 | 89.901 | 519 | 512 |
| Full write (262144 pages) | 1759.456 | 1739.731 | 519 | 512 |

For the same 4 MiB of writes, scattered writes on 6.0 take **12.15×** as long as packed writes. The first write to each shared PT must split the page table and acquire data-page references for its present leaf entries. Compared with 5.1, scattered writes are **8.28%** faster and full writes are **1.12%** faster.

For full writes, the 11 batch times range from 1722.927 to 1947.030 ms on 5.1 and from 1726.633 to 2027.761 ms on 6.0. The difference in medians falls within measurement variance across both releases.

The copied PT count is derived by subtracting the page-table pages freed on immediate exit in the same batch from the total freed on exit. The parent holds the original mapping until the child exits, and the child only writes to existing pages without adding or removing mappings, so each split private PT is freed once on exit. The delta is identical across all 11 batches. On 5.1, fork allocates private copies of all PTs upfront, covering all 512 PTs of the prefaulted region in all four cases.
