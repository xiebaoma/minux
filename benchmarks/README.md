# Minux benchmarks

English | [简体中文](README.zh-CN.md)

Each benchmark lives in its own subdirectory alongside its source code, reproduction steps, and report. Invoke the shared [Makefile](Makefile) from the repository root; build outputs go into `build/benchmarks/`.

| Benchmark | Platform | Instructions and reports |
| --- | --- | --- |
| [fork and page-table copy-on-write](fork/) | Minux (x86-64 / RISC-V), macOS, Linux | [Minux 6.0 vs. 5.1](fork/README.md) |
| [VMA lookup and updates](vma/) | Minux (x86-64 / RISC-V), macOS, Linux | [Linked list vs. augmented AVL tree](vma/README.md) |
| [VFS dentry lookup and directory updates](dentry/) | Minux (x86-64 / RISC-V), macOS, Linux | [Linked list vs. global hash table](dentry/README.md) |
