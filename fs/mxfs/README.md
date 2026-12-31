# MXFS

[磁盘格式与使用方法](../../docs/MXFS.md) · [共享格式定义](../../include/minux/mxfs_format.h) · [宿主机格式化工具](../../tools/mkfs.mxfs.c)

`block.c` 封装整块读写及刷新，`super.c` 负责超级块与根 inode 只读探测，`space.c` 管理数据块和 inode 编号位图，`extent.c` 实现 Extent Tree 显式小端编解码与节点校验，`inode.c` 实现 256 B 磁盘 inode 编解码、整块 Read-Modify-Write 与对象生命周期管理。普通启动保留 ramfs 根文件系统。运行 `make test-mxfs` 可在临时镜像上验证格式、探测、并发、故障注入以及跨启动的空间与 inode 持久化。
