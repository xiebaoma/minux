# MXFS

[磁盘格式与使用方法](../../docs/MXFS.md) · [共享格式定义](../../include/minux/mxfs_format.h) · [宿主机格式化工具](../../tools/mkfs.mxfs.c)

`block.c` 封装整块读写及刷新，`super.c` 负责超级块解码、校验与只读探测。v6.3 保留 ramfs 根文件系统。
