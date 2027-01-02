# MXFS v1 磁盘格式、目录与 VFS 挂载

用 `mkfs.mxfs` 初始化独立的 raw 镜像后，RISC-V 内核在 QEMU 中探测超级块与根 inode，校验并打印布局，随后照常使用 ramfs 根文件系统。v6.4 增加了数据块与 inode 位图分配器，v6.5 在此基础上确定了 256 B 磁盘 inode 与一级 Extent Tree 索引格式，并实现了持久化 inode 对象的创建、读取、整块修改与回收。v6.6 沿用上述磁盘格式，内核可按 inode 编号读写普通文件，支持稀疏文件。v6.7 在 RISC-V 正式内核上把通过检查的可写 MXFS 挂至 `/disk`，支持按名字查找、创建、读写与枚举普通文件。v6.8 在相同的 v1 格式上加入子目录、截断至零、删除和延迟回收。v6.9 明确 VFS 与 MXFS 同步接口、正常关机与重启流程及离线镜像检查工具 `fsck.mxfs`。可直接挂载 v6.7/v6.8 合法镜像，早期按编号创建的无名 inode 不会自动获得文件名。

## 创建、格式化和探测

直接执行 `make run` 时，若 `build/mxfs.img` 尚不存在，构建脚本会自动创建并格式化一张 64 MiB 默认镜像并挂载到 `/disk`，后续关机、重启和重新编译均原样复用该镜像。

如需单独创建和管理自定义路径的镜像，可在仓库根目录执行以下命令（选用尚不存在的路径，避免和已有镜像混淆）：

```sh
make mkfs.mxfs
python3 tools/mkblankdisk.py --size-mib 64 demo.img
build/mkfs.mxfs demo.img
make run DISK=demo.img
```

`make mkfs.mxfs` 使用宿主机 C 编译器构建工具。对已有镜像而言，`make`、`make run` 及重启都不会重新格式化或覆盖已有数据。上例启动成功时会打印布局和挂载结果。

```text
mxfs: v1 blocks=16384 inodes=4096 block_size=4096 inode_size=256 root_ino=1
mxfs: block_bitmap=1 inode_bitmap=2 inode_table=3 data_start=259 data_blocks=16125
vfs: mounted MXFS on /disk (read-write)
```

确认出现挂载成功日志后，在 Minux shell 中执行以下命令。退出后使用同一镜像再次启动，运行 `cat /disk/note` 应能读回两行。

```sh
cd /disk
echo original > note
echo first > note
echo second >> note
ls
cat note
mkdir -p work/src
echo sample > work/src/file
rm work/src/file
rmdir work/src work
cd ..
poweroff
```

`>` 在打开时创建或清空文件，`>>` 在每次写入时追加到最新文件尾。重启后 `note` 应只含 `first` 和 `second` 两行，`work` 已删除。**若启动提示 `/disk is volatile ramfs`，该目录内的写入只在本次运行有效。** 启动时不会修复或重新格式化磁盘。

格式化前请先停用该镜像。工具只打开已有普通文件，拒绝跟随目标文件的符号链接，并尝试取得全文件的建议写锁。默认逐段检查整张镜像，任何非零字节都会阻止写入。只有确定要丢弃原有文件系统时才使用 `build/mkfs.mxfs --force demo.img`（简写 `-f`）。

工具保留文件和容量。强制格式化先清除旧超级块，然后与普通格式化一样写两张位图、在 inode 表首项初始化根 inode（`ino = 1`）并清零其余表项、最后写入超级块并执行 `fsync`。格式化不清除数据区，内核分配时清零整个数据块。v6.5 不兼容此前根 inode 全零的旧镜像，探测与初始化阶段会显式拒绝未初始化的根 inode，需使用 `--force` 重新格式化开发测试镜像。

## 布局和单位

MXFS 占用整个镜像，无分区表或引导区。五个区域连续排列，无空隙，所有起始位置均为从盘首算起的绝对块号。

```mermaid
flowchart LR
    S["超级块 (块 0)"] --> B["块位图 (块 1)"]
    B --> I["inode 位图 (inode_bitmap_start)"]
    I --> T["inode 表 (inode_table_start)"]
    T --> D["数据区 (data_start 至盘尾)"]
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

块 0 的全部 4096 B 归超级块使用。多字节整数显式按小端编码。宿主机与内核共用[偏移和布局计算](../include/minux/mxfs_format.h)，分别在[格式化工具](../tools/mkfs.mxfs.c)和[内核模块](../fs/mxfs/super.c)中按固定字节偏移编解码，不直接 `memcpy` C 结构体。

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

## 位图与 inode 定位

两张全局位图都从第 0 位开始，每字节低位优先。第 `n` 位位于相对位图起点的第 `n / 8` 个字节，掩码为 `1 << (n % 8)`。0 表示空闲，1 表示占用或不可分配。最后一块中超出有效范围的尾位全部置 1。

| 位图 | 第 n 位代表 | 格式化后的占用范围 | 空闲范围（按位编号） |
|---|---|---|---|
| 块位图 | 块 n，含元数据 | `[0, data_start)` | `[data_start, block_count)` |
| inode 位图 | inode n + 1 | 位 0，分配给根 inode | `[1, inode_count)` |

inode 编号由其在预分配 inode 表中的位置隐含确定，不在 256 B 记录内重复保存。对 `1 <= ino <= inode_count`，通过 `mxfs_inode_loc` 先校验边界和防溢出，再按下式换算绝对块号与块内字节偏移：

```text
block_no = inode_table_start + (ino - 1) / 16
offset   = ((ino - 1) % 16) * 256
```

以 64 MiB 镜像为例，inode 1 在块 3 的偏移 0，inode 16 在同一块的偏移 3840，inode 17 在块 4 的偏移 0。格式化时仅初始化根 inode（`ino = 1`），其余未分配槽位保持全零。

## 磁盘 inode 布局（256 B）

每条磁盘 inode 固定为 256 B，全部多字节整数采用小端编码，划分为四个连续区域：

| 字节范围 | 大小 | 内容 |
|---|---:|---|
| 0–31 | 32 B | 基础元数据 |
| 32–95 | 64 B | 时间信息（4 × 16 B） |
| 96–127 | 32 B | 扩展元数据 |
| 128–255 | 128 B | Extent Tree 根节点 |

### 字段定义与语义

| 字节偏移 | 大小 | 类型 | 字段 | 含义 |
|---:|---:|---|---|---|
| 0 | 4 B | u32 | `mode` | 文件类型与权限，复用 `stat.h` 定义，当前支持普通文件（`S_IFREG`）与目录（`S_IFDIR`） |
| 4 | 4 B | u32 | `nlink` | 硬链接计数（新建普通文件为 1，新建目录与根目录为 2） |
| 8 | 4 B | u32 | `uid` | 用户 ID，当前预留并初始化为 0 |
| 12 | 4 B | u32 | `gid` | 用户组 ID，当前预留并初始化为 0 |
| 16 | 8 B | u64 | `size` | 文件逻辑字节大小（空文件为 0，允许逻辑空洞） |
| 24 | 8 B | u64 | `blocks` | 占用的 4096 B MXFS 块数（统计文件数据块与外部 Extent 索引块，不含 inode 表自身） |
| 32 | 16 B | timestamp | `atime` | 最后访问时间：`s64 sec`（偏移 +0）、`u32 nsec`（+8，`< 10⁹`）、`u32 reserved`（+12，为 0） |
| 48 | 16 B | timestamp | `mtime` | 最后修改内容时间，布局同上 |
| 64 | 16 B | timestamp | `ctime` | 最后修改 inode 状态时间，布局同上 |
| 80 | 16 B | timestamp | `btime` | 创建时间，布局同上；v6.5 创建时四项时间戳均初始化为 0 |
| 96 | 4 B | u32 | `flags` | 文件属性标志，预留并初始化为 0 |
| 100 | 4 B | u32 | `generation` | inode 复用代数，预留并初始化为 0 |
| 104 | 24 B | u8[24] | `reserved` | 未来扩展预留，创建时清零，更新已有 inode 时原样保留 |
| 128 | 128 B | extent_root | `extent_root` | 内嵌 Extent Tree 根节点 |

`mkfs.mxfs` 写入的根 inode（`ino = 1`）初始值为 `mode = S_IFDIR | 0755`、`nlink = 2`，其余数值和时间戳为 0，`extent_root` 为合法空树，暂不分配根目录数据块或目录项。VFS 运行时字段（如函数指针、`open_refs`、内存锁、引用计数及路径名）绝不写入磁盘。

## Extent Tree 磁盘格式

MXFS 使用 Extent Tree 记录文件逻辑块号（`u32`）到磁盘绝对物理块号（`u64`）的连续区间映射。v1 最大深度限制为 `depth <= 1`，同时在节点头中保留向多级树扩展的格式空间。

### 节点与记录布局

所有根节点（128 B）和外部节点（4096 B）均以统一的 16 B `mxfs_extent_header` 开头，随后紧跟固定 16 B 的记录项（同一节点内不允许混放 `Extent` 与 `Index`）：

- **Header（16 B）**：`magic`（+0，`u32`，固定为 `0x5845584D` 即 ASCII `MXEX`，与超级块魔数区分）、`entries`（+4，`u16`，有效记录数）、`depth`（+6，`u16`，到叶子节点的距离）、`flags`（+8，`u32`，置 0）、`reserved`（+12，`u32`，置 0）。
- **Extent（16 B，`depth = 0`）**：`logical_start`（+0，`u32`）、`length`（+4，`u32`，`> 0`）、`physical_start`（+8，`u64`），表示左闭右开连续映射 `[logical_start, logical_start + length) -> [physical_start, physical_start + length)`，目标块换算为 `physical_start + (logical_block - logical_start)`。
- **Extent Index（16 B，`depth = 1`）**：`logical_start`（+0，`u32`，对应子节点的最小逻辑块号）、`reserved`（+4，`u32`，置 0）、`child_block`（+8，`u64`，外部叶子节点所在的物理数据块号）。

根节点容量为 `(128 - 16) / 16 = 7` 项；外部节点独占一个 4096 B 数据块，容量为 `(4096 - 16) / 16 = 255` 项。新建空文件或目录时初始化为空树：`magic = MXFS_EXTENT_MAGIC`、`entries = 0`、`depth = 0`、`flags = 0`、`reserved = 0`，后续 112 B 记录区全部清零。

### `depth = 0` 结构（内嵌直接映射）

文件不超过 7 段不相邻连续区间时，Extent 直接保存在 inode 末尾 128 B 中，无需分配外部索引块：

```mermaid
flowchart TD
    I["Inode 256 B: 元数据 128 B + Extent Root 128 B"]
    H["Root Header 16 B: magic=MXEX, depth=0, entries=k (0..7)"]
    E0["Extent 0: logical [L0, L0+len0) -> physical [P0, P0+len0)"]
    EK["Extent k-1: logical [Lk, Lk+lenk) -> physical [Pk, Pk+lenk)"]
    D0["数据区连续物理块 P0 .. P0+len0-1"]
    DK["数据区连续物理块 Pk .. Pk+lenk-1"]

    I --> H
    H --> E0
    H --> EK
    E0 --> D0
    EK --> DK
```

### `depth = 1` 结构（单级外部叶子节点）

当根节点需要容纳第 8 段 Extent 时，根节点升高为 `depth = 1` 并存放最多 7 条 `Extent Index`，每条指向一个 `depth = 0` 的 4096 B 外部叶子块（每块最多 255 条 Extent，总计最多 `7 × 255 = 1785` 条 Extent）：

```mermaid
flowchart TD
    R["Inode Extent Root 128 B: magic=MXEX, depth=1, entries=m (1..7)"]
    X0["Index 0: logical_start=min0, child_block=B0"]
    XM["Index m-1: logical_start=min_m, child_block=Bm"]
    L0["外部叶子块 B0 (4096 B): depth=0, entries<=255"]
    LM["外部叶子块 Bm (4096 B): depth=0, entries<=255"]
    P0["数据区物理块区间"]
    PM["数据区物理块区间"]

    R --> X0
    R --> XM
    X0 --> L0
    XM --> LM
    L0 --> P0
    LM --> PM
```

### 格式不变量与树操作

1. **有序与无重叠**：节点内及跨叶子节点的全部 Extent 按 `logical_start` 严格递增且互不重叠（`prev.logical_start + prev.length <= next.logical_start`），允许逻辑空洞，物理块号不要求有序。
2. **区间与边界安全**：`length > 0`，`logical_start + length` 不溢出 `u32`，所有 Extent 物理区间与 `child_block` 必须落在 `[data_start, block_count)` 数据区内且无重复子块指针。
3. **v6.6 操作策略**：
   - 查找采用有序数组前驱二分查找（选择满足 `logical_start <= target` 的最后一项）。
   - 在同一个 inode 的同一叶子内，先尝试合并逻辑与物理地址均首尾相接的区间。可以向左、向右或同时向两侧合并。只有无法合并时才需要空槽。跨叶相邻区间保留各自的记录。
   - 目标在首个索引键之前时选择第一个叶子。每次插入后，索引键都等于对应叶子的首项起点。分裂非末尾叶子时，后续索引及对应叶子指针一起后移。
   - 根节点写满 7 个 Extent 后插入第 8 个时，分配 1 个外部叶子块迁入全部 8 个 Extent，根节点升为 `depth = 1`（1 条 Index）。
   - 外部叶子块插入第 256 个 Extent 时，统一采用 **128 + 128 对半分裂**，暂不做顺序追加特殊分裂或相邻节点借位；根节点已满 7 条 Index 且仍需分裂时返回 `-EFBIG` 并保持原树不变。

**容量取决于插入顺序。** 7 × 255 = 1785 是全部叶子填满时的上限。若按逻辑块号递增插入互不相邻的映射，前六个叶子各保留 128 项，最后一个叶子装满 255 项，合计 1023 项。再追加一项需要第八个索引，此时返回 `-EFBIG`。此限制只影响需要分裂的插入，仍可覆盖已有数据、合并连续映射或向其他未满的叶子插入。

### 文件寻址与稀疏文件

```c
ssize_t mxfs_file_read(struct mxfs *fs, u64 ino, u64 offset, void *buf, size_t count);
ssize_t mxfs_file_write(struct mxfs *fs, u64 ino, u64 offset, const void *buf, size_t count);
```

接口在可睡眠的内核任务中使用，调用方提供内核缓冲区和显式字节偏移。读写不改变四项时间戳。零长度请求不分配空间、不访问磁盘。非零请求要求存在已分配的普通文件，目录返回 `-EISDIR`，未分配编号返回 `-ENOENT`。

1. 读取 inode 后先按 `size` 判断 EOF。读起点位于或超过 EOF 时返回 0，跨 EOF 只复制剩余字节。写入时先用减法检查请求范围，再计算末尾偏移。
2. 需要寻址时，先解码本次请求的全部外部叶子（最多 7 个）。校验每个叶子非空、首项与父索引相符、末项不越过下一个索引，并核对 `blocks`、块位图和数据区间。拒绝同一 inode 内的重复物理映射、索引与数据共用一块，以及完全位于 EOF 之外的映射。校验失败返回 `-EINVAL`，读盘错误原样传播，均不会被当作空洞。此检查不扫描其他 inode。
3. 对每段计算 `logical = offset / 4096`、`pos = offset % 4096` 和 `n = min(remaining, 4096 - pos)`。根索引和叶子分别做前驱二分查找。若 `logical - logical_start < length`，物理块为 `physical_start + (logical - logical_start)`。已校验树的查询结果 0 代表空洞，块 0 始终留给超级块。
4. 读取映射块时，整块读成功后才复制所需片段。空洞直接向输出填零。写入已有块时，整块覆盖可省去读取，局部覆盖按整块读改写。写入空洞只分配请求触及的块，局部写以全零块为底。跨 EOF 跳写还会清零旧末块中新暴露的间隙。
5. 文件大小取原大小与成功写入末尾的较大值。`size` 统计逻辑字节，`blocks` 统计实际数据块和外部叶子块，每块 4096 B。填补文件中间的空洞会改变块计数，但不缩小文件。

例如，向空文件的 1 MiB 偏移写入 5 字节后，`size = 1048581`、`blocks = 1`，仅逻辑块 256 有映射。前 1 MiB 读取全为零，读取不会分配磁盘空间。稀疏文件与普通连续文件共用磁盘格式和读写接口。

**文件大小上限**由 Extent 的右开终点决定。最高可映射逻辑块为 `UINT_MAX - 1`，`MXFS_MAX_FILE_SIZE = UINT_MAX × 4096 = 16 TiB − 4 KiB`。超出此范围的写请求整体返回 `-EFBIG`。不能用 `ssize_t` 表示的请求长度返回 `-EOVERFLOW`。

## 目录记录与路径操作

根 inode 编号为 1。新建目录的 `size` 和 `blocks` 均为 0，首次插入记录时分配数据块。记录全部删除后目录仍可保留空槽。目录通过同一套 Extent Tree 映射完整的 4096 B 逻辑块，禁止空洞。扣除外部叶子后的块数必须等于 `size / 4096`。每个目录块由变长记录恰好填满。多字节字段使用小端编码。

| 块内记录的相对偏移 | 长度 | 字段 |
|---|---:|---|
| 0 | 8 B | `ino`，0 表示空闲 |
| 8 | 2 B | `rec_len`，包括头部、文件名和填充 |
| 10 | 1 B | `name_len`，文件名字节数 |
| 11 | 1 B | `type`，目录为 4，普通文件为 8 |
| 12 | 可变 | 文件名字节，无结尾 NUL。写入时清零填充 |

`rec_len` 至少为 16，须按 8 字节对齐且不能跨块。有效名字长度为 1 到 255 字节，不能含 NUL 或斜杠，也不能是 `.` 或 `..`。VFS 的完整路径仍限 128 字节（含末尾 NUL）。挂载前扫描根目录的记录边界、名字、类型和 inode 位图引用。查找时进一步检查目标 inode 与记录类型、链接数和大小。遇到损坏的记录返回 `-EIO`。挂载检查不替代全盘一致性检查。

每次查找或创建只加载一次目录树，扫描全部记录，发现同名记录重复即报错。创建时记录第一个足够大的空槽位置，扫描确认名字不存在后才写入。按最小对齐长度切分空槽，余量不足 16 字节就并入新记录。没有合适槽位时在目录末尾增加一整块。

`getdents64` 的游标 0 和 1 分别合成 `.` 和 `..`。之后游标等于目录字节偏移加 2。跳过空槽，输出缓冲区放不下时保留当前有效项。枚举从所在块起点验证记录边界，游标落在记录中间或超出末尾时返回 `-EINVAL`。

### 创建和回滚

1. 预留 dentry、运行时 inode 和所需的块缓冲区。分配 inode 编号并刷新位图，再写入并刷新新 inode。普通文件的 `nlink` 初始为 1，子目录为 2，权限来自 `mkdirat` 的低 12 位。
2. 复用空槽时写入并刷新对应目录块。创建子目录还要将父目录的 `nlink` 加一并持久化。扩容时先准备数据块和必要的外部叶子，再按目录数据、变更的叶子、父 inode 的顺序写入并逐步刷新。父子共享表块时，用含有新子 inode 的最新块副本更新父槽位。
3. 成功后才向 VFS 发布目录大小和新 dentry。扩容准备失败且落盘状态明确时，先退回未引用的块，再用保留的表块副本清空子 inode 并释放编号。写入或 Flush 失败（包括回滚途中）立即冻结实例，停止后续写入。异常断电可能留下已分配但没有名字的 inode。

### 删除、截断与资源复用

正常目录的 `nlink` 为 2 加直接子目录数。`rmdir` 扫描盘上每一块的全部记录，遇到有效子项返回 `-ENOTEMPTY`。只有空槽的目录允许删除。普通文件增删不改变父目录链接数。

1. `unlink` 和 `rmdir` 核对名字、类型、inode 编号与记录长度，清零整条记录后恢复 `rec_len`，写回并 Flush。存活的父目录不合并空槽、不收缩，后续创建可以复用或切分空槽。
2. 将目标 inode 的 `nlink` 置零并刷新。删除目录还要将父目录的 `nlink` 减一并刷新。同表块时沿用刚写入的最新副本。VFS 随后摘除名字，旧 fd 的 `fstat` 可见 `st_nlink == 0`，仍能读写。立即重建同名文件会得到独立的 inode。
3. 最后一个引用归还时，`mxfs_truncate_locked` 校验并保存旧树，将 `size`、`blocks` 和根映射重置为空并持久化。依次归还实际映射的数据块和外部叶子，每块分别写回位图并 Flush。空洞和内联根不占独立的块。
4. 最终删除还会清零 inode 槽并刷新，再归还编号。删除和截断都不需要新磁盘空间。Next Fit 沿原游标继续搜索，可用空间会增加，下一次分配未必返回刚释放的编号。

以可写模式带 `O_TRUNC` 打开已有普通文件时只执行第 3 步，保留文件名、权限和 inode 编号。即使没有后续写入，成功打开时文件也已清空。其他打开对象保留各自偏移，普通覆盖写保留未覆盖的尾部。

[目录实现](../fs/mxfs/dir.c) · [VFS 回调](../fs/mxfs/vfs.c) · [锁与引用](FS.md#磁盘文件的锁与引用)

## 内核接口、并发与持久化语义

[启动流程](../init/main.c)在发现设备后调用 `mxfs_probe`：先读取块 0 校验超级块布局，再只读读取 `inode_table_start` 首块校验根 inode（拒绝全零旧镜像与损坏的根元数据），探测失败不影响 ramfs 启动。

`mxfs_init(dev, &fs)` 独占设备，重复建立可写实例返回 `-EBUSY`。初始化加载两张位图并校验盘上根 inode。挂载失败或销毁实例时释放设备。磁盘结构 `struct mxfs_disk_inode` 保持 256 B。运行时 `struct mxfs_inode` 内嵌 VFS inode，由挂载实例管理。无名对象最终回收时从实例链表摘除，卸载只释放剩余的内存对象。实例使用**单把可睡眠 [Mutex](SCHED.md#可睡眠互斥锁)（`fs->lock`）**串行化一次完整的文件读写或元数据操作：

- 位图分配与回收、空闲统计查询、4096 B inode 表块 Read-Modify-Write、共用 `scratch` 缓冲（避免在内核栈上分配 4 KiB 缓冲）以及错误冻结状态 `failed` 均受同一把 `fs->lock` 保护。
- 空间管理层拆分为公开加锁接口（如 `mxfs_alloc_inode` / `mxfs_free_inode`）与内部持锁接口（`mxfs_alloc_inode_locked` / `mxfs_free_inode_locked` 等）。`inode.c` 全程持 `fs->lock` 调用 `*_locked` 版本，既避免递归获取非递归 Mutex，又消除了直接调用底层位图接口与正在进行的 inode 对象操作之间的竞争窗口。VFS 回调直接使用持锁接口。运行期磁盘 I/O 期间不持有 VFS 自旋锁，块层用设备互斥锁串行化扇区与 Flush 请求。
- 写请求单独保存 inode 表块，整块提交时只更新目标槽位。叶子各有独立的内存副本。位图分配完成后才借用 `scratch` 暂存分裂的 256 项，复制到两个叶子后再复用于块 I/O。请求退出时释放所有副本。

| 接口 | 行为 |
|---|---|
| `mxfs_alloc_block` / `mxfs_free_block` | 分配（并清零 4096 B）或释放一个绝对数据块号，同步写回位图并 Flush。 |
| `mxfs_alloc_inode` / `mxfs_free_inode` | 位图层面的编号分配与释放（`ino >= 2`），不读写 inode 表。 |
| `mxfs_get_space` | 读取当前 `free_blocks` 与 `free_inodes`。 |
| `mxfs_sync` | 在 `fs->lock` 保护下同步实例：已进入 `failed` 冻结态的实例保持冻结并返回 `-EIO`；正常实例执行一次设备 Flush，不重写已落盘的数据或元数据，Flush 失败时冻结实例并传播错误。 |
| `mxfs_inode_create` | 分配编号、编码初始元数据与空 Extent Tree、整块 RMW 写回并 Flush；读取目标块失败时自动回滚已分配的位图位。 |
| `mxfs_inode_read` | 校验编号范围与位图占用位，读取所在块并解码校验 256 B 记录，成功后才写入调用方输出；未分配返回 `-ENOENT`。 |
| `mxfs_inode_write` | 读取完整 4096 B 块，禁止篡改已有文件类型，仅更新目标 256 B 槽位并保留同块其余 15 个 inode，写回后 Flush。该接口只落盘元数据并做本地格式校验，不维护块位图；写入非空 `extent_root` 映射前须由调用方先通过 `mxfs_alloc_block` 分配对应物理块（v6.6 起由文件数据管理模块统一负责分配与建图）。 |
| `mxfs_inode_delete` | 拒绝根 inode、未分配编号及仍含数据块或索引映射（`-EBUSY`）的 inode；先将盘上 256 B 槽位清零并 Flush，再调用 `mxfs_free_inode` 归还位图。 |

### 提交顺序与短写

普通覆盖不改变映射和大小，同一次请求中的连续覆盖共用一次 Flush。在引入新映射或扩展文件之前，先刷新之前的覆盖段。对于新增映射，按下列顺序执行，每一步成功后才进入下一步。

| 顺序 | 操作 | 持久化边界 |
|---|---|---|
| 1 | 按 Next Fit 分配清零的数据块，尝试合并，必要时分配新叶子。完成内存中的树变更 | 每次分配都刷新对应的位图块 |
| 2 | 写文件数据 | Flush 成功后才写外部叶子或 inode |
| 3 | 写变动的外部叶子 | 分裂时先写新右叶并 Flush，再写缩短的原叶并 Flush |
| 4 | 提交 inode 表块，包含根索引、`size` 和 `blocks` | Flush 成功后才将本段计入成功字节数 |

写请求分别记录已处理字节数和已确认持久化的连续前缀。若中途遇到空间耗尽、树容量耗尽或 I/O 错误，已有持久化前缀就返回其长度，否则返回负错误码。普通覆盖之后的读失败仍允许刷新已写前缀。写入或 Flush 失败时不再发起后续写操作，即使返回正的短写长度，实例也会冻结。读请求发生错误时只返回已复制的完整片段，尚未复制任何字节时返回负错误码。

### 同步、关机流程与错误处理

MXFS 当前采用同步写回策略，无 Page Cache 或异步后台刷盘线程。数据块、Extent 叶子、目录块、inode 表和位图在每次修改路径中均按提交顺序主动执行设备 Flush。在此基础上提供轻量级同步接口，为正常关机、重启以及后续异步缓存演进建立统一边界：

- **VFS 与 MXFS 同步**：`struct vfsmount` 提供可选的 `sync` 回调。`vfs_sync_all()` 遍历已挂载树，对提供回调的挂载先释放 `fs_lock` 自旋锁，再获取挂载实例锁 `op_lock` 调用回调。`ramfs` 和 `procfs` 不提供该回调；无持久化挂载时直接返回 `0`。若某个挂载同步失败，`vfs_sync_all()` 保留首个错误并继续同步其余挂载。本版本暂不提供用户态 `sync()`、`fsync()`、`fdatasync()` 系统调用。
- **正常关机与重启顺序**：`poweroff`、`reboot` 和 `halt` 在 [`prepare_shutdown()`](../kernel/syscall.c) 中共用同一流程：
  1. 关本地中断后调用 `vfs_shutdown_begin()` 进入关机态，拒绝新的外部文件系统操作，并让出 CPU 排空正在执行的磁盘操作（`active_ops == 0`）。
  2. 调用 `task_shutdown_files()` 释放所有任务的打开文件表与工作目录/根目录引用，同步完成已 unlink 文件和已删除目录的延迟回收。
  3. 在全部引用释放和延迟回收完成后调用 `vfs_sync_all()`，确保回收期间最后写入的 inode、Extent Tree 与位图也完成最终设备 Flush。
  4. 调用 `tty_flush_output()` 刷新排队的错误与终端输出；若 `vfs_sync_all()` 失败则输出紧急告警 `Filesystem sync failed (<err>), data loss possible`，随后打印 `Minux: power off` / `Minux: reboot` 并继续执行原定的硬件关机、重启或停机，不拒绝关机、不无限重试、不主动触发 `panic`。
  5. 若文件系统在关机前或关机回收期间已进入 `failed` 冻结态，`mxfs_sync()` 绝不清除冻结状态，也不会将其报告为同步成功。异常 `panic` 或宿主机强行终止 QEMU 不经过上述正常同步流程。
- **运行期错误与持久化边界**：
  - 提交前的参数错误和纯读取失败（包括超级块、位图、inode 表、数据块、外部叶子和目录块读取失败）原样向上传播错误码，不会冻结实例。创建 inode 后读取表块失败时先回滚位图再返回错误；文件或目录扩容在落盘状态仍明确时退回尚未被引用的资源。
  - 数据、叶子、目录、位图或 inode 的写入或 Flush 一旦失败，底层可能只有部分扇区落盘。实例立即进入 `failed` 冻结态，后续操作统一返回 `-EIO`，绝不盲目释放可能仍被磁盘引用的块。最后一次引用释放期间若回收失败，内核记录 inode 编号与错误码、冻结实例并回收内存对象。
  - **持久化保证边界**限定在块设备正确兑现 Flush 语义的正常运行、正常关机与正常重启场景。当前不引入 Journal/WAL、事务、文件系统级 CoW、磁盘 clean/dirty 标志或断电自动恢复；异常断电或中途设备故障不保证跨多块元数据更新的原子性（例如位图先于映射落盘可能留下已分配但未引用的块或不可达 inode），此类不一致由宿主机 `fsck.mxfs` 离线检测报告。当前仍不支持任意长度截断、改名、硬链接、软链接或动态挂卸载。

[内核接口](../include/minux/mxfs.h) · [空间分配](../fs/mxfs/space.c) · [Extent 编解码](../fs/mxfs/extent.c) · [树操作](../fs/mxfs/tree.c) · [inode 管理](../fs/mxfs/inode.c) · [文件读写](../fs/mxfs/file.c)

## 离线一致性检查（`fsck.mxfs`）

宿主机工具 [`tools/fsck.mxfs.c`](../tools/fsck.mxfs.c) 以只读方式打开停止使用后的 raw 磁盘镜像，离线检查 MXFS v1 全局结构与空间分配一致性，不依赖内核或 QEMU，也不会修改镜像中的任何字节（初版仅检查报错，不自动修复）：

```sh
make fsck.mxfs
./build/fsck.mxfs demo.img
```

工具复用 [`include/minux/mxfs_format.h`](../include/minux/mxfs_format.h) 的偏移定义与 `mxfs_compute_layout()`，按显式小端解码和无溢出边界校验依次执行：

1. **超级块与位图保留位**：核对魔数、版本号、块与 inode 尺寸、`root_ino == 1`、镜像实际字节容量及各区域起始块号；校验块位图中固定元数据区 `[0, data_start)` 以及两张位图末尾超出有效计数的保留尾位全部置 `1`。
2. **inode 表与 Extent Tree**：顺序扫描全部 inode 槽位，检查已分配 inode 的文件类型、权限位、大小上限、目录整块对齐、时间戳、`nlink`（普通文件为 `1`，目录至少为 `2`）及内联/一级外部叶子 Extent Tree（头部、容量、非零长度、逻辑单调不重叠、父索引首键一致、EOF 边界、目录无空洞、`blocks` 精确等于数据块加外部叶子块）；同时用全局物理块集合拦截同 inode / 跨 inode 重复映射、数据块与索引块冲突及引用空闲块。
3. **目录树与全局位图对账**：用显式 BFS 队列从根 inode `1` 遍历可达目录树（防损坏环路导致无限递归），检查变长记录对齐与块覆盖、合法文件名、跨目录块重名、悬空引用、类型匹配、无硬链接、无目录环，并校验每个目录的 `nlink == 2 + 直接子目录数`。最终独立重建 `expected_inode_bitmap` 与 `expected_block_bitmap` 并与盘上位图及空闲槽清零状态逐位比对，报告不可达 inode、泄漏数据块或非法引用空闲资源。

镜像完全一致时输出各阶段 `OK` 与 `Filesystem is clean.` 并返回退出码 `0`；发现格式损坏或文件系统不一致时向标准错误输出具体 `ERROR:` 原因并返回 `1`；命令行参数错误、目标文件无法打开、宿主机 I/O 失败或内存不足时返回 `2`。

## 回归验证

`make test-fsck-mxfs` 与 `make test-mxfs` 在独立临时镜像上运行完整自动化验证（不触碰用户工作区已有镜像）：

- **离线检查与损坏镜像测试（`make test-fsck-mxfs`）**：在宿主机覆盖合法最小盘、64 MiB 盘、跨位图块盘，以及含空文件、空目录、删空保留槽位目录、多块目录、稀疏文件、多外部叶子文件和合法保留字段的镜像；同时基于合法镜像副本逐项注入超级块/布局错误、镜像截断、位图保留位错误、根 inode 与普通 inode 损坏、非法目录记录与重名、悬空引用、目录环、Extent 越界/重叠/物理块冲突、不可达 inode、数据块泄漏及位图不一致，验证退出码、错误信息及镜像只读零修改。[fsck 测试脚本](../tests/test_fsck_mxfs.py)
- **格式化与只读探测**：覆盖最小 5 块盘、64 MiB 盘、位图跨块盘，校验超级块、位图及格式化根 inode 字节内容；验证未初始化根 inode 的旧镜像、损坏超级块及 `blkdebug` 扇区读故障均被准确识别且不影响 ramfs 启动。
- **空间与 inode 内核自测**：在内存模拟盘上覆盖小端固定偏移编解码、255 项外部叶子节点校验、跨块（inode 16/17）创建与 RMW 邻项隔离、删除清零与编号复用、19 类损坏元数据拦截、超级块/位图/表块读写及 Flush 故障注入与回滚冻结，以及多任务同块并发 RMW 与并发创建/回收压力测试，结束时核对 buddy 页帧与 slab 对象零泄漏。
- **跨启动持久化与宿主机独立字节解析**：分别对空间分配器（16 块盘）和持久化 inode（80 块跨表块盘）执行两次独立 QEMU 启动，宿主机用独立的 Python 二进制解析器按规范偏移逐字节核对盘上位图、保留/修改后的 inode、Extent 记录以及已删除槽位的清零状态。
- **文件与同步内核自测**：在内存盘验证 256 轮确定性随机读写、非对齐覆盖、EOF 截止与扩展间隙补零、稀疏文件上限、左右合并、升级、正逆序多次分裂、满根短写、块别名与跨叶损坏拒绝。注入内存不足、磁盘满和数据、外部叶子、目录块、inode 读写与 Flush 故障，验证 `mxfs_sync` 与多挂载 `vfs_sync_all` 的刷盘、错误保留与冻结语义，以及三个任务的并发读改写。
- **文件双启动**：在 1152 块临时镜像上，`mxfs-file-write` 创建 3 个普通文件，分别使用内嵌映射、一个外部叶子和两个外部叶子。Python 独立解析原始树和位图，核对全部文件字节及 EOF 后的填零；`mxfs-file-readback` 重启后按原编号再次逐字节读取。宿主机还检查读回前后的镜像摘要一致。
- **目录和 VFS** 覆盖空槽切分、跨块扩容、记录损坏、目录数据块读失败恢复、耗尽 inode 或块、外部叶子分配失败、回滚和冻结。并发测试在设备回调内主动切换任务，检查 ramfs 和 procfs 的进展、冷查找、同名独占创建、短写后的大小及挂载资源释放。
- **正式启动与跨启动验证** 覆盖无盘关机、损坏目录和 shell 操作。第一次专用启动创建 84 个长文件名，覆盖 3 个目录块，验证共享偏移、并发追加和分批枚举。第二次启动按名字读回，再创建第 85 个文件，每次关机后均通过宿主机独立解析与 `fsck.mxfs` 校验。[用户程序](../tests/user/mxfs.c) · [启动用例](../tests/test_mxfs_vfs.c)
- **生命周期、关机故障与多启动重启回归** 在内存盘上检查多叶子稀疏文件、块和编号同时耗尽、1000 次建删、并发重建与截断、分阶段 Flush 失败。在 QEMU 中注入 `poweroff` 与 `reboot` 最终 Flush 失败、关机前已冻结实例同步失败，以及关机释放最后一个已 unlink 文件引用时的位图写失败，核对错误日志与硬件关机/重启完成语义。跨启动综合回归在同一临时镜像上连续执行多次冷启动与真实内核 `reboot`，覆盖多级目录、跨块覆盖与追加、截断至零、稀疏空洞、外部 Extent 叶子、持有已删除文件/目录关机回收及已回收空间复用，并在每次 QEMU 退出后运行 `fsck.mxfs` 验收。

[宿主机及 QEMU 测试](../tests/test_mxfs.py) · [空间管理自测](../tests/test_mxfs_space.c) · [inode 管理自测](../tests/test_mxfs_inode.c) · [文件自测](../tests/test_mxfs_file.c) · [块接口自测](../tests/test_block.c)
