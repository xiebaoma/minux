# Minux 性能测试

[English](README.md) | 简体中文

每个测试主题使用一个子目录，源码、复现步骤和报告放在一起。共用的 [Makefile](Makefile) 在仓库根目录调用，构建产物写入 `build/benchmarks/`。

| 测试 | 平台 | 报告 |
| --- | --- | --- |
| [fork 与页表写时复制](fork/) | 单核 x86-64 QEMU | [Minux 6.0 与 5.1 对比](fork/README.zh-CN.md) |
