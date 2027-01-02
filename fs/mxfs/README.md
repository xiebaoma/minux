# MXFS

[磁盘格式与使用方法](../../docs/MXFS.md) · [共享格式定义](../../include/minux/mxfs_format.h) · [宿主机格式化工具](../../tools/mkfs.mxfs.c) · [离线检查工具](../../tools/fsck.mxfs.c)

v6.9 在 RISC-V 正式内核中将可写 MXFS 挂载至 `/disk`，根文件系统仍为 ramfs。支持多级目录、普通文件读写、截断至零、删除、按引用延迟回收，以及正常关机与重启期间的最终同步和离线镜像一致性检查。按 inode 编号访问的公开接口自行加锁，VFS 回调使用内部持锁接口。

| 模块 | 职责 |
|---|---|
| [block.c](block.c) · [super.c](super.c) | 整块 I/O、设备刷新、实例级同步 `mxfs_sync`、写失败冻结，超级块与根 inode 只读探测 |
| [space.c](space.c) | 数据块与 inode 编号的 Next Fit 位图分配和回收 |
| [inode.c](inode.c) | 持久化 inode 编解码、整块读改写和对象生命周期管理 |
| [extent.c](extent.c) · [tree.c](tree.c) | 节点编解码与校验，逻辑块查找、合并、升级、分裂与整树回收 |
| [file.c](file.c) | 字节读写、空洞与扩展、提交顺序和短写处理 |
| [dir.c](dir.c) | 目录块校验、查找、空槽切分、扩容、创建回滚、删除、判空与枚举 |
| [vfs.c](vfs.c) | 挂载、同步回调与实例释放、运行时 inode 生命周期与 VFS 回调 |

运行 `make test-fsck-mxfs` 与 `make test-mxfs` 可在独立临时镜像上验证离线检查器、损坏镜像识别、并发、故障回滚与冻结，以及跨冷启动与真实重启的文件内容和位图一致性。[测试覆盖范围](../../docs/MXFS.md#回归验证)
