# MXFS

[磁盘格式与使用方法](../../docs/MXFS.md) · [共享格式定义](../../include/minux/mxfs_format.h) · [宿主机格式化工具](../../tools/mkfs.mxfs.c)

v6.6 通过 `mxfs_file_read()` 和 `mxfs_file_write()` 按 inode 编号读写普通文件。接口接收内核缓冲区和字节偏移，支持非对齐覆盖、追加和稀疏写入。普通启动只读探测 MXFS，根文件系统仍为 ramfs。

| 模块 | 职责 |
|---|---|
| [block.c](block.c) · [super.c](super.c) | 整块 I/O、刷新及写失败冻结，超级块与根 inode 只读探测 |
| [space.c](space.c) | 数据块与 inode 编号的 Next Fit 位图分配和回收 |
| [inode.c](inode.c) | 持久化 inode 编解码、整块读改写和对象生命周期管理 |
| [extent.c](extent.c) · [tree.c](tree.c) | 节点编解码与校验，逻辑块查找、合并、升级及分裂 |
| [file.c](file.c) | 字节读写、空洞与扩展、提交顺序和短写处理 |

运行 `make test-mxfs` 可在独立临时镜像上验证格式、并发、故障回滚与冻结以及跨启动的文件内容和位图。[测试覆盖范围](../../docs/MXFS.md#回归验证)
