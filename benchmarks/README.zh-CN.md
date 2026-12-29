# Minux 性能测试

[English](README.md) | 简体中文

每个测试主题使用一个子目录，源码、复现步骤和报告放在一起。共用的 [Makefile](Makefile) 在仓库根目录调用，构建产物写入 `build/benchmarks/`。

| 测试 | 平台 | 运行说明与报告 |
| --- | --- | --- |
| [fork 与页表写时复制](fork/) | Minux（x86-64 / RISC-V）、macOS、Linux | [Minux 6.0 与 5.1 对比](fork/README.zh-CN.md) |
| [VMA 查找与更新](vma/) | Minux（x86-64 / RISC-V）、macOS、Linux | [链表与增强 AVL 树对比](vma/README.zh-CN.md) |
| [VFS dentry 查找与目录更新](dentry/) | Minux（x86-64 / RISC-V）、macOS、Linux | [链表与全局哈希表对比](dentry/README.zh-CN.md) |
