# MXFS v1 磁盘格式、空间与 inode 管理

用 `mkfs.mxfs` 初始化独立的 raw 镜像后，RISC-V 内核在 QEMU 中探测超级块与根 inode，校验并打印布局，随后照常使用 ramfs 根文件系统。v6.4 增加了数据块与 inode 位图分配器，v6.5 在此基础上确定了 256 B 磁盘 inode 与一级 Extent Tree 索引格式，并实现了持久化 inode 对象的创建、读取、整块修改与回收。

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

### 格式不变量与 v6.6 演进约定

1. **有序与无重叠**：节点内及跨叶子节点的全部 Extent 按 `logical_start` 严格递增且互不重叠（`prev.logical_start + prev.length <= next.logical_start`），允许逻辑空洞，物理块号不要求有序。
2. **区间与边界安全**：`length > 0`，`logical_start + length` 不溢出 `u32`，所有 Extent 物理区间与 `child_block` 必须落在 `[data_start, block_count)` 数据区内且无重复子块指针。
3. **v6.6 操作策略约定**（v6.5 仅完成格式、编解码、空树初始化与本地校验，完整寻址与树变更留待 v6.6）：
   - 查找采用有序数组前驱二分查找（选择满足 `logical_start <= target` 的最后一项）。
   - 插入优先合并逻辑区间与物理区间均首尾相接的相邻 Extent。
   - 根节点写满 7 个 Extent 后插入第 8 个时，分配 1 个外部叶子块迁入全部 8 个 Extent，根节点升为 `depth = 1`（1 条 Index）。
   - 外部叶子块插入第 256 个 Extent 时，统一采用 **128 + 128 对半分裂**，暂不做顺序追加特殊分裂或相邻节点借位；根节点已满 7 条 Index 且仍需分裂时返回 `-EFBIG` 并保持原树不变。

## 内核接口、并发与持久化语义

[启动流程](../init/main.c)在发现设备后调用 `mxfs_probe`：先读取块 0 校验超级块布局，再只读读取 `inode_table_start` 首块校验根 inode（拒绝全零旧镜像与损坏的根元数据），探测失败不影响 ramfs 启动。

调用者独占可写块设备后，通过 `mxfs_init(dev, &fs)` 建立实例，加载两张位图并校验盘上根 inode。实例使用**单把可睡眠 [Mutex](SCHED.md#可睡眠互斥锁)（`fs->lock`）**统一串行化所有元数据操作：

- 位图分配与回收、空闲统计查询、4096 B inode 表块 Read-Modify-Write、共用 `scratch` 缓冲（避免在内核栈上分配 4 KiB 缓冲）以及错误冻结状态 `failed` 均受同一把 `fs->lock` 保护。
- 空间管理层拆分为公开加锁接口（如 `mxfs_alloc_inode` / `mxfs_free_inode`）与内部持锁接口（`mxfs_alloc_inode_locked` / `mxfs_free_inode_locked` 等）。`inode.c` 全程持 `fs->lock` 调用 `*_locked` 版本，既避免递归获取非递归 Mutex，又消除了直接调用底层位图接口与正在进行的 inode 对象操作之间的竞争窗口。持锁进行磁盘 I/O 期间不持有自旋锁、不长时间关中断。

| 接口 | 行为 |
|---|---|
| `mxfs_alloc_block` / `mxfs_free_block` | 分配（并清零 4096 B）或释放一个绝对数据块号，同步写回位图并 Flush。 |
| `mxfs_alloc_inode` / `mxfs_free_inode` | 位图层面的编号分配与释放（`ino >= 2`），不读写 inode 表。 |
| `mxfs_get_space` | 读取当前 `free_blocks` 与 `free_inodes`。 |
| `mxfs_inode_create` | 分配编号、编码初始元数据与空 Extent Tree、整块 RMW 写回并 Flush；读取目标块失败时自动回滚已分配的位图位。 |
| `mxfs_inode_read` | 校验编号范围与位图占用位，读取所在块并解码校验 256 B 记录，成功后才写入调用方输出；未分配返回 `-ENOENT`。 |
| `mxfs_inode_write` | 读取完整 4096 B 块，禁止篡改已有文件类型，仅更新目标 256 B 槽位并保留同块其余 15 个 inode，写回后 Flush。该接口只落盘元数据并做本地格式校验，不维护块位图；写入非空 `extent_root` 映射前须由调用方先通过 `mxfs_alloc_block` 分配对应物理块（v6.6 起由文件数据管理模块统一负责分配与建图）。 |
| `mxfs_inode_delete` | 拒绝根 inode、未分配编号及仍含数据块或索引映射（`-EBUSY`）的 inode；先将盘上 256 B 槽位清零并 Flush，再调用 `mxfs_free_inode` 归还位图。 |

### 错误处理与当前限制

- 参数非法、越界、重复释放或读取阶段 I/O 错误不会破坏磁盘状态，直接返回对应负错误码（在 `create` 尚未写 inode 表块前发生读失败会回滚位图）。
- 一旦位图或 inode 表块在写入或 `mxfs_flush` 阶段失败，磁盘可能处于部分扇区落盘的不确定状态，实例立即标记 `failed = true` 并冻结，后续操作统一返回 `-EIO`，防止基于失步状态继续破坏镜像。
- **当前阶段限制**：暂未实现 inode cache（所有读写直达块层并同步 Flush）、文件数据块寻址与读写（v6.6）、目录项与 VFS 挂载（v6.7）、数据块/外部索引块截断回收与打开引用生命周期（v6.8）、全盘一致性检查（v6.9）以及 Journal/事务/CoW 任意断电原子性。

[内核接口](../include/minux/mxfs.h) · [空间分配](../fs/mxfs/space.c) · [Extent 编解码](../fs/mxfs/extent.c) · [inode 管理](../fs/mxfs/inode.c)

## 回归验证

`make test-mxfs` 在临时镜像上运行完整自动化验证（不触碰用户工作区已有镜像）：

- **格式化与只读探测**：覆盖最小 5 块盘、64 MiB 盘、位图跨块盘，校验超级块、位图及格式化根 inode 字节内容；验证未初始化根 inode 的旧镜像、损坏超级块及 `blkdebug` 扇区读故障均被准确识别且不影响 ramfs 启动。
- **空间与 inode 内核自测**：在内存模拟盘上覆盖小端固定偏移编解码、255 项外部叶子节点校验、跨块（inode 16/17）创建与 RMW 邻项隔离、删除清零与编号复用、19 类损坏元数据拦截、读写/Flush 故障注入与回滚冻结，以及多任务同块并发 RMW 与并发创建/回收压力测试，结束时核对 buddy 页帧与 slab 对象零泄漏。
- **跨启动持久化与宿主机独立字节解析**：分别对空间分配器（16 块盘）和持久化 inode（80 块跨表块盘）执行两次独立 QEMU 启动，宿主机用独立的 Python 二进制解析器按规范偏移逐字节核对盘上位图、保留/修改后的 inode、Extent 记录以及已删除槽位的清零状态。

[宿主机及 QEMU 测试](../tests/test_mxfs.py) · [空间管理自测](../tests/test_mxfs_space.c) · [inode 管理自测](../tests/test_mxfs_inode.c) · [块接口自测](../tests/test_block.c)
