# MXFS

[磁盘格式与使用方法](../../docs/MXFS.md) · [共享格式定义](../../include/minux/mxfs_format.h) · [宿主机格式化工具](../../tools/mkfs.mxfs.c)

`block.c` 封装整块读写及刷新，`super.c` 负责超级块解码、校验与只读探测，`space.c` 管理数据块和 inode 编号。普通启动保留 ramfs 根文件系统。运行 `make test-mxfs` 可在临时镜像上验证格式、只读探测和跨启动的分配与回收。
