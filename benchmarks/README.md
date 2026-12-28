# Minux benchmarks

English | [简体中文](README.zh-CN.md)

Each benchmark lives in its own subdirectory alongside its source code, reproduction steps, and report. Invoke the shared [Makefile](Makefile) from the repository root; build outputs go into `build/benchmarks/`.

| Benchmark | Platform | Report |
| --- | --- | --- |
| [fork and page-table copy-on-write](fork/) | Single-core x86-64 QEMU | [Minux 6.0 vs. 5.1](fork/README.md) |
