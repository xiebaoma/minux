# MXFS v1 磁盘格式与空间管理

用 `mkfs.mxfs` 初始化独立的 raw 镜像后，RISC-V 内核在 QEMU 中探测超级块，校验并打印布局，随后照常使用 ramfs 根文件系统。v6.4 增加了内核空间分配接口，沿用 v6.3 定义的 MXFS v1 磁盘格式。

## 创建、格式化和探测

在仓库根目录执行以下命令。选用尚不存在的路径，避免和已有镜像混淆。

```sh
make mkfs.mxfs
python3 tools/mkblankdisk.py --size-mib 64 demo.img
build/mkfs.mxfs demo.img
make run DISK=demo.img
```

`make mkfs.mxfs` 使用宿主机 C 编译器构建工具。创建镜像、格式化和启动是三个独立操作。`make`、`make run` 及重启都不会格式化镜像。上例启动时可见以下两行。

```text
mxfs: v1 blocks=16384 inodes=4096 block_size=4096 inode_size=256 root_ino=1
mxfs: block_bitmap=1 inode_bitmap=2 inode_table=3 data_start=259 data_blocks=16125
```

格式化前请先停用该镜像。工具只打开已有普通文件，拒绝跟随目标文件的符号链接，并尝试取得全文件的建议写锁。默认逐段检查整张镜像，任何非零字节都会阻止写入。只有确定要丢弃原有文件系统时才使用 `build/mkfs.mxfs --force demo.img`（简写 `-f`）。

工具保留文件和容量。强制格式化先清除旧超级块，然后与普通格式化一样写两张位图、清零 inode 表、最后写入超级块并执行 `fsync`。格式化不清除数据区，内核分配时清零整个数据块。打开、校验、写入或同步失败时工具返回非零退出码。写入中断可能留下不完整的元数据，v1 没有事务回滚或崩溃恢复。

## 布局和单位

MXFS 占用整个镜像，无分区表或引导区。五个区域连续排列，无空隙，所有起始位置均为从盘首算起的绝对块号。

```mermaid
flowchart LR
    S["超级块<br/>块 0"] --> B["块位图<br/>块 1"]
    B --> I["inode 位图<br/>inode_bitmap_start"]
    I --> T["inode 表<br/>inode_table_start"]
    T --> D["数据区<br/>data_start 至盘尾"]
```

每块 4096 B，包含 8 个连续的 512 B 扇区。块号和 inode 号均为无符号 64 位整数。块号从 0 开始，inode 号从 1 开始，0 表示无效 inode。每条 inode 记录占 256 B，每块容纳 16 条。每个位图块容纳 32768 位。

### 计算各区域边界

镜像字节数必须是 4096 的整数倍。格式化工具默认每 16384 B 容量预留一条 inode 记录，向下取整。这个比例只决定预留数量。内核直接使用盘上的 `inode_count`，允许其他密度。

```text
block_count = disk_bytes / 4096
inode_count = floor(disk_bytes / 16384)      # 仅 mkfs.mxfs

block_bitmap_blocks = ceil(block_count / 32768)
inode_bitmap_blocks = ceil(inode_count / 32768)
inode_table_blocks  = ceil(inode_count / 16)

block_bitmap_start = 1
inode_bitmap_start = block_bitmap_start + block_bitmap_blocks
inode_table_start  = inode_bitmap_start + inode_bitmap_blocks
data_start         = inode_table_start + inode_table_blocks
data_blocks        = block_count - data_start
```

至少保留 inode 1 和一个数据块，因此要求 `inode_count >= 1` 且 `data_start < block_count`。最小镜像为 5 块（20 KiB）。向上取整使用商加余数非零标志，避免先加后除溢出。对任意 64 位计数，三项元数据块数各自至多为 2⁶⁰，相加再加超级块仍在 64 位范围内。确认边界后才计算数据区长度。

### 64 MiB 示例

镜像共 16384 块，预留 4096 个 inode。

| 区域 | 块号范围（含两端） | 块数 |
|---|---:|---:|
| 超级块 | 0 | 1 |
| 块位图 | 1 | 1 |
| inode 位图 | 2 | 1 |
| inode 表 | 3–258 | 256 |
| 数据区 | 259–16383 | 16125 |

## 超级块

块 0 的全部 4096 B 归超级块使用。多字节整数显式按小端编码。宿主机与内核共用[偏移和布局计算](../include/minux/mxfs_format.h)，分别[编码](../tools/mkfs.mxfs.c)和[解码](../fs/mxfs/super.c)。内存中的 `struct mxfs_layout` 只保存可变的布局信息，不参与磁盘字节排列。

| 字节偏移 | 字节数 | 类型 | 字段 | v1 含义 |
|---:|---:|---|---|---|
| 0 | 4 | u32 | magic | ASCII `MXFS`，字节 `4D 58 46 53`，小端数值 `0x5346584D` |
| 4 | 4 | u32 | version | 1 |
| 8 | 4 | u32 | block_size | 4096 |
| 12 | 4 | u32 | inode_size | 256 |
| 16 | 8 | u64 | block_count | 整盘块数 |
| 24 | 8 | u64 | inode_count | 预留的 inode 总数 |
| 32 | 8 | u64 | block_bitmap_start | 1 |
| 40 | 8 | u64 | inode_bitmap_start | inode 位图首块 |
| 48 | 8 | u64 | inode_table_start | inode 表首块 |
| 56 | 8 | u64 | data_start | 首个数据块 |
| 64 | 8 | u64 | root_ino | 1 |
| 72 | 4024 | bytes | reserved | 格式化时全部置零，探测时忽略 |

v1 不持久化空闲计数、挂载次数、日志信息、UUID 或校验和。

## 位图与 inode 表

两张全局位图都从第 0 位开始，每字节低位优先。第 `n` 位位于相对位图起点的第 `n / 8` 个字节，掩码为 `1 << (n % 8)`。0 表示空闲，1 表示占用或不可分配。最后一块中超出有效范围的尾位全部置 1。

| 位图 | 第 n 位代表 | 格式化后的占用范围 | 空闲范围（按位编号） |
|---|---|---|---|
| 块位图 | 块 n，含元数据 | `[0, data_start)` | `[data_start, block_count)` |
| inode 位图 | inode n + 1 | 位 0，预留给根目录 | `[1, inode_count)` |

inode 表在格式化时连续预分配并全部清零。对 `1 <= ino <= inode_count` 的记录，按下式计算所在块和块内字节偏移。

```text
block_no = inode_table_start + (ino - 1) / 16
offset   = ((ino - 1) % 16) * 256
```

以 64 MiB 镜像为例，inode 1 在块 3 的偏移 0，inode 16 在同一块的偏移 3840，inode 17 在块 4 的偏移 0。预留 inode 1 只设置位图，尚未写入根目录内容。

## 内核入口与边界

[块接口](../fs/mxfs/block.c)先将设备容量向下取整为完整块数，检查块号后再乘以 8 换算扇区号。`mxfs_read_block`、`mxfs_write_block` 和 `mxfs_flush` 复用通用块层并传递错误。写入后需要显式刷新，单块传输失败时可能已有部分扇区完成。

[启动流程](../init/main.c)在发现设备后调用 `mxfs_probe`。它只读取块 0，区分全零超级块、错误魔数、不支持的版本、格式错误和 I/O 失败。内核检查设备对齐、固定字段和总容量，再从设备块数与盘上 inode 数计算各区应有的起点并逐项比对，拒绝重叠、空隙、容量不足及越界。只有通过全部校验才返回布局。探测失败也会继续初始化 ramfs。

探测通过只说明超级块描述的布局有效。普通启动不加载位图、不分配空间，也不挂载 MXFS。v6.4 只管理数据块和 inode 编号，尚未实现 inode 内容、文件数据寻址、目录项或 VFS 接入。

## 空间管理

调用者独占块设备后，通过 `mxfs_init(dev, &fs)` 建立可写实例。同一设备只能有一个可写实例，调用者负责保证独占，避免两个内存副本分别分配同一位。设备只读或没有写回调时返回 `-EROFS`，缺少 Flush 回调时返回 `-ENOTSUP`。初始化先校验超级块，再逐块为两张位图分配内存，读入全部内容。元数据块、根 inode 或尾部填充位中出现 0 时返回 `-EINVAL`。任何失败都会释放已申请的资源，输出空指针，不修复镜像。

两张位图共用一套以位号为单位的 Next Fit 实现。每张位图保存页指针数组、盘上起点、有效区间、空闲计数和游标。初始化时扫描重建计数，游标从有效区间起点开始。分配从游标查找首个空闲位，走到末尾后回绕，最多扫描一轮。成功后游标移至下一位，释放时游标不动。空闲计数为零时直接返回 `-ENOSPC`。最小镜像只有根 inode，仍可分配唯一的数据块。

| 接口 | 行为 |
|---|---|
| `mxfs_alloc_block` / `mxfs_free_block` | 分配或释放一个绝对数据块号。分配时清零 4096 B，释放时保留数据内容。 |
| `mxfs_alloc_inode` / `mxfs_free_inode` | 分配或释放一个从 2 开始的 inode 编号，不读写 inode 表。 |
| `mxfs_get_space` | 在同一把锁下读取 `free_blocks` 和 `free_inodes`。 |
| `mxfs_destroy` | 调用者等所有使用者退出后释放内存，销毁过程不写盘。 |

分配、释放和查询须在可睡眠的任务上下文中执行。每个实例用一把 [Mutex](SCHED.md#可睡眠互斥锁) 保护两张位图、计数、游标、错误状态和一个共用的 4096 B 临时缓冲区。越界、释放保留位或重复释放返回 `-EINVAL`，不发起写入。分配失败时输出编号为 0。

### 同步写回

1. 分配数据块时，先把临时缓冲区清零，写入目标数据块。
2. 把受影响的一个位图块复制到临时缓冲区，修改目标位并写回这一个块。
3. 调用 `mxfs_flush`。成功后才更新内存中的目标字节、计数和分配游标，并向调用者返回结果。

上述步骤全程持锁。写入或 Flush 失败时，首次操作返回底层错误，当前实例进入错误状态。后续分配、释放和空间查询返回 `-EIO`。即使内存副本没有变化，磁盘也可能已写入部分扇区，不能据此推断写入已回滚。正常重启后重新读取位图，不保证异常断电时多块写入的原子性。

[内核接口](../include/minux/mxfs.h) · [空间分配实现](../fs/mxfs/space.c)

## 回归验证

`make test-mxfs` 使用临时镜像运行三类检查。

- 正式内核探测格式化后的镜像、损坏的超级块及注入扇区读失败的设备。每次启动都在 ramfs 写入并读回文件，关机后核对整张镜像的摘要。
- 自测内核使用稀疏内存设备，在第 32767 和 32768 位之间跨块，记录写入的扇区与 Flush 顺序。还覆盖游标回绕、清零、空间耗尽、非法释放、初始化失败、写入和 Flush 故障以及两个任务并发分配与回收。
- 同一张 16 块镜像独立启动两次 QEMU。首次释放块 4 和 inode 2，保留块 5 和 inode 3。第二次从盘上重建计数，重新取得 4 和 2，跳过仍占用的编号，取得块 6 和 inode 4。宿主机在两次关机后分别逐字节校验整个镜像。

[宿主机及 QEMU 测试](../tests/test_mxfs.py) · [空间管理自测](../tests/test_mxfs_space.c) · [块接口自测](../tests/test_block.c)
