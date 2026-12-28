# VMA lookup and updates

English | [简体中文](README.zh-CN.md)

[vma_bench.c](vma_bench.c) is a portable user-space benchmark built exclusively on standard POSIX interfaces (`mmap`, `munmap`, `fork`, `waitpid`, `getrusage`, `clock_gettime`). The same source file compiles and runs directly on Minux (`x86_64` and `riscv`), macOS, and Linux.

On systems that expose `/proc/<pid>/maps` (Minux and Linux), warm-up and teardown phases also cross-check the kernel's live VMA ranges and counts inside the test arena. On Minux, `getrusage(RUSAGE_CHILDREN)` (`MINUX_RUSAGE_BASE`) additionally reports the kernel `mm_dup` and `mm_destroy` phase latencies during `fork`.

## Running

### Minux on QEMU (x86-64 or RISC-V)

Set up the toolchain per the [build guide](../../docs/BUILD.md) and run from the repository root. The `check` target boots QEMU headlessly, runs `/bin/vma_bench` from `minux$`, powers off cleanly, saves the serial log, and validates all samples with [summarize.py](summarize.py).

```sh
# Smoke check (1 warm-up + 1 measured batch per size)
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv SMOKE=1 check

# Full run (1 warm-up + 11 measured batches per size)
make -s -f benchmarks/Makefile BENCH=vma check
make -s -f benchmarks/Makefile BENCH=vma ARCH=riscv check
```

Smoke logs go to `build/benchmarks/vma/<arch>/smoke.log`; full logs go to `build/benchmarks/vma/<arch>/serial.log`. You can also boot interactively (`make -f benchmarks/Makefile BENCH=vma run`) or on real x86-64 hardware and invoke `vma_bench` or `vma_bench --smoke` at the `minux$` prompt.

### macOS and Linux (native host)

Build and run natively with the host C compiler (`HOST_CC`, defaulting to `cc`):

```sh
# Build native binary into build/benchmarks/vma/host/vma_bench
make -s -f benchmarks/Makefile BENCH=vma host

# Run directly (prints raw records and a median ns/op summary table)
./build/benchmarks/vma/host/vma_bench

# Or run and validate via summarize.py
make -s -f benchmarks/Makefile BENCH=vma SMOKE=1 check-host
make -s -f benchmarks/Makefile BENCH=vma check-host
```

(`macos` and `linux` targets are also provided as aliases alongside `host`.)

To re-summarize any saved log file:

```sh
python3 benchmarks/vma/summarize.py build/benchmarks/vma/x86_64/serial.log
```

## Workloads

For each scale $N \in \{16, 64, 256, 1024, 4096\}$, the benchmark reserves a contiguous virtual arena of $6N$ pages and punches $N$ three-page gaps from top to bottom, leaving $N$ unpopulated three-page anonymous VMAs separated by three-page holes. Unmapped gaps keep adjacent VMAs from being merged by Linux or macOS. Static buffers are used throughout so no heap allocations disturb the virtual address layout.

| Workload | Ops / batch | Operation |
| --- | ---: | --- |
| `find_gap` | 4096 | Call `munmap` on the middle page of shuffled unmapped gaps (POSIX no-op), isolating syscall + VMA lookup without page-table edits or mutations. |
| `fault` | 64 | First-touch write fault on the middle page of shuffled unpopulated VMAs, exercising VMA hit lookup and demand-zero page fault handling. |
| `map_auto` | 64 | Unhinted `mmap(NULL, 4 * page_size, ...)` with alternating `PROT_READ` / `PROT_READ \| PROT_WRITE` permissions so consecutive mappings do not merge and cannot fit inside the three-page arena gaps. |
| `map_hint` | 64 | Map one page at the middle page of shuffled three-page gaps (leaving one unmapped guard page on each side to prevent VMA merging). |
| `unmap` | 64 | Remove the standalone one-page mappings inserted by `map_hint`, timed separately. |
| `split` | 64 | `munmap` the middle page of shuffled three-page VMAs, splitting each into two one-page VMAs. |
| `fork` | 16 | `fork()` + immediate child `_exit(0)` + `waitpid()` across $N$ unpopulated VMAs. On Minux, kernel `mm_dup` and `mm_destroy` times are also recorded via `getrusage`. |

Mutating workloads (`fault`, `map_hint`/`unmap`, `split`) restore modified slots back to unpopulated three-page VMAs outside the timed interval so every workload and batch starts from the exact same $N$-VMA shape. Batch 0 warms up the workload, and batches 1–11 rotate driver order.

## Timing and logs

Timing uses `clock_gettime(CLOCK_MONOTONIC)`. Layout construction, permutation generation, restoration, `/proc/<pid>/maps` verification, and output run outside the timed intervals.

- `vma_begin <mode> <batches> <page_bytes>` records the run mode (`smoke` or `full`), measured batch count, and system page size in bytes.
- `vma_ns <vmas> <workload> <ops> <b1> ... <bK>` records the operation count per batch and total nanoseconds for each measured batch.
- `vma_mm <vmas> <dup|destroy> <ops> <b1> ... <bK>` (Minux only) records kernel `mm_dup` and `mm_destroy` nanoseconds collected via `getrusage(RUSAGE_CHILDREN)` across the `fork` batches.
- `vma_end` marks a complete run, followed in full mode by a human-readable median `ns/op` table.
