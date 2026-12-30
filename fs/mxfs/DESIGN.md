# MXFS 设计前调查：Minux 的存储与 VFS

本文记录移除 ext2 后的源码现状，供后续设计架构无关的持久化文件系统时查阅。调查范围从内核发现设备到普通文件 I/O、挂载和回收。磁盘布局、空间分配算法、索引结构和事务机制均留待后续设计。

**两种架构共用 VFS 和块设备接口，当前只有 RISC-V 能把运行期磁盘交给内核。** RISC-V 上的 virtio-blk 支持扇区读写、显式刷新和错误传播。x86-64 还需要内核存储后端。

## 1. 启动与设备发现

正式内核在 `start_kernel()` 中依次初始化任务、根文件系统和中断，再启动网络和用户态。根文件系统阶段有两条独立路径。代码见 [init/main.c](../../init/main.c) 和 [init/rootfs.c](../../init/rootfs.c)。

1. `kernel_init_rootfs()` 调用平台钩子 `platform_probe_boot_disk()`，把返回的设备指针或 `NULL` 存入 `boot_disk`。此时本地总中断尚未开启。
2. `rootfs_init(void)` 调用 `ramfs_mount()` 解包内置 initramfs，通过 `vfs_mount_root()` 建立根挂载，注册 `/dev/console`，挂载 procfs，最后用 `vfs_set_root()` 发布根。失败时回收已创建的资源，错误传回启动代码。此路径独立于磁盘内容。

| 调查项 | RISC-V（QEMU virt） | x86-64（UEFI） |
|---|---|---|
| 引导介质 | QEMU 用 `-kernel` 加载内核。默认无数据盘，`make run DISK=已有镜像路径` 可接入 raw 格式的 virtio-blk 设备。[arch/riscv/Makefile](../../arch/riscv/Makefile) | QEMU 用只读 USB 存储提供 FAT32 启动镜像。UEFI 加载器通过固件文件协议读取 `\EFI\BOOT\MINUX.ELF`，在 `exit_boot_services` 成功后进入内核。[arch/x86_64/Makefile](../../arch/x86_64/Makefile) · [uefi/loader.c](../../arch/x86_64/uefi/loader.c) |
| 设备发现 | `virt_probe_devices()` 遍历设备树，记录 `HW_DEV_VIRTIO_MMIO` 和 MMIO 资源。平台探测时取出资源并转换地址。[boot.c](../../arch/riscv/boot.c) · [virt.c](../../arch/riscv/virt.c) | `scan_pci()` 调用 `pci_scan_ecam()`，已有 PCI 枚举、配置空间访问和 BAR 探测能力。[kernel.c](../../arch/x86_64/kernel.c) · [drivers/pci/pci.c](../../drivers/pci/pci.c) |
| 运行期后端 | `platform_probe_boot_disk()` 调用 `probe_virtio_disk(0, …)`，返回首个匹配成功的 virtio-mmio 块设备。遇到 `-ENODEV` 跳过该设备，其他探测错误终止扫描并记录错误。[virt.c](../../arch/riscv/virt.c) · [blk.c](../../drivers/virtio/blk.c) | `platform_probe_boot_disk()` 返回 `NULL`。当前内核构建包含通用块层和 PCI 代码，缺少把存储控制器接到块层的驱动。固件读取启动文件的能力仅用于引导。[kernel.c](../../arch/x86_64/kernel.c) · [架构构建清单](../../arch/x86_64/Makefile) |

### 在 RISC-V QEMU 中接入空白盘

在仓库根目录运行以下命令。首次使用时创建镜像，之后直接用第二条命令启动。

```sh
python3 tools/mkblankdisk.py
make run DISK=mxfs.img
```

[mkblankdisk.py](../../tools/mkblankdisk.py) 默认在当前目录创建 128 MiB 的 `mxfs.img`。工具只设置新文件的长度，所有扇区读出均为零，盘上没有分区表或文件系统元数据。路径已存在时，创建命令会报错并保留原文件。

可指定输出路径和容量。`--size-mib` 接受正整数，单位为 MiB。例如，创建并接入一块 256 MiB 的数据盘。

```sh
python3 tools/mkblankdisk.py --size-mib 256 data.img
make run DISK=data.img
```

将镜像放在构建目录之外，以便 `make clean` 后继续使用。`make` 和 `make run` 都不会创建或重写镜像。省略 `DISK` 时默认无盘启动，指定的文件缺失时 QEMU 会报错。Minux 从内置 initramfs 启动，只探测这块数据盘。

接入默认镜像时，可在启动日志中核对容量和读写状态。

```text
virtio-blk: 262144 sectors of 512 bytes, read-write
```

容量等于扇区数乘以 512 字节。128 MiB 对应 262144 个扇区，256 MiB 对应 524288 个扇区。`read-write` 表示 Minux 将其识别为可读写的 VirtIO Block 设备。

### RISC-V 的设备初始化

在 [drivers/virtio/blk.c](../../drivers/virtio/blk.c) 中，`virtio_blk_probe()` 通过 [drivers/virtio/mmio.c](../../drivers/virtio/mmio.c) 的 `virtio_mmio_match()` 检查魔数、设备 ID 2 和 MMIO 版本 2。驱动协商 `VIRTIO_F_VERSION_1`，并按设备能力协商 `VIRTIO_BLK_F_RO` 和 `VIRTIO_BLK_F_FLUSH`，初始化队列 0，调用 `virtio_mmio_ready()`，再用 `virtio_mmio_config64()` 读取配置偏移 0 的容量。读取前后核对配置代次，避免拼接两次不同的容量值。

驱动有 3 个静态设备槽，同一 MMIO 地址重复探测复用已成功初始化的实例。每个实例内嵌 `struct block_device`、队列和 DMA 缓冲区。只读盘设置 `read_only` 并省略写回调。驱动只在协商了 `VIRTIO_BLK_F_FLUSH` 时安装 `flush` 回调。正式启动只公布一个 `boot_disk`，按序号探测附加盘的 `arch_probe_test_disk()` 只在自测中可用。

### 跨架构的边界

两种架构都编入 [block/block.c](../../block/block.c)，共用 [include/minux/block.h](../../include/minux/block.h) 和 [include/minux/init.h](../../include/minux/init.h)。文件系统能通过设备指针访问容量、只读状态和扇区 I/O。设备树、PCI、MMIO、DMA、队列和时钟由平台及后端处理。

当前向上层提供的是可选的整盘指针。通用层尚无块设备注册表、按名称打开磁盘的接口、分区子设备或独占挂载管理。`struct vfsmount.dev` 是 VFS 分配给挂载实例的标识，不能据此找到 `struct block_device`。同一物理范围存在多个访问者时，设备选择、生命周期和写入协调都需要显式处理。

## 2. 从文件访问到扇区完成

正式内核的 ramfs 和 procfs 在内存中处理文件访问。当前可执行的磁盘读写路径由块设备自测直接触发。下面把已经存在的普通文件调用链与块 I/O 调用链列在一起，中间的文件偏移映射由接入的持久化文件系统提供。

### 打开、读取和写入普通文件

两种架构的系统调用分派都进入 [fs/fdtable.c](../../fs/fdtable.c)，文件及路径操作再进入 [fs/vfs.c](../../fs/vfs.c)。架构入口见 [arch/riscv/syscall.c](../../arch/riscv/syscall.c) 和 [arch/x86_64/syscall.c](../../arch/x86_64/syscall.c)。

| 操作 | 调用顺序与数据流 |
|---|---|
| 打开 | `sys_openat()` → `vfs_open_path()` → `open_locked()` → `walk_locked()` → `dentry_lookup_locked()`。按路径分量查缓存，未命中时调用父目录的 `lookup`。创建和截断按标志触发。成功后 fd 表持有 `struct file`。 |
| 读 | `sys_read()` → `file_io()` → `read_to_user()` → `vfs_read_at()` → `inode->read`。普通文件回调将内容读入内核缓冲区，随后复制到用户地址，按实际复制量推进 `file->pos`。 |
| 写 | `sys_write()` → `file_io()` → `write_from_user()` → `vfs_file_write()` → `inode->write`。先把用户数据复制到内核缓冲区，按回调返回的正字节数推进位置。`O_APPEND` 在每次 VFS 写入时取当前文件末尾。 |
| 内核调用者 | `vfs_read_at()` 和 `vfs_write_at()` 接受显式字节偏移。执行程序时，`kernel/exec.c` 打开文件，`kernel/elf.c` 用 `vfs_read_at()` 读取 ELF。 |

`file_io()` 用 512 字节栈缓冲区分批复制，允许非对齐的文件偏移和长度。一次调用已传输部分数据后遇到错误，向用户返回已完成字节数。内核直接调用 VFS 时可以传入更大的缓冲区。这里的分批大小只影响系统调用路径。

内核执行文件的调用点见 [kernel/exec.c](../../kernel/exec.c) 和 [kernel/elf.c](../../kernel/elf.c)。ELF 加载器的 `read_exact()` 会循环处理短读。文件回调必须如实返回可用字节数，以便调用者区分 EOF、部分传输和错误。

### 文件系统与块层之间

inode 回调收到文件内的字节偏移。持久化文件系统需要根据文件和卷的状态确定涉及的设备范围，检查越界，再发起扇区请求。以下换算只描述设备接口。

* 对设备内字节位置 `p`，扇区号为 `p / BLK_SECTOR_SIZE`，扇区内偏移为 `p % BLK_SECTOR_SIZE`。例如从设备字节 510 读取 6 字节，涉及扇区 0 的最后 2 字节和扇区 1 的前 4 字节。
* 块层只接受整扇区。更新扇区的一部分且需要保留其余内容时，调用者要取得原内容、修改对应字节并写回整扇区。两次调用之间设备锁已释放，其他写者可能插入，必须考虑整个读改写过程的并发。
* 当前仓库已移除旧的磁盘文件系统实现，[Makefile](../../Makefile) 的 `FS_DIRS` 只包含 `fs`、`fs/ramfs` 和 `fs/proc`。`blk_read()`、`blk_read_cached()` 和 `blk_write()` 的具体调用方式可对照 [block/block.c](../../block/block.c) 与 [tests/test_block.c](../../tests/test_block.c)。

### 通用块层与 RISC-V 驱动

| 请求 | 通用层 | 驱动与数据方向 |
|---|---|---|
| 直接读 | `blk_read()` → `read_sectors()` → `dev->read_sector` | `read_sector()` 提交 `VIRTIO_BLK_T_IN`。设备向驱动缓冲区写数据和状态，驱动校验后复制给调用者。 |
| 缓存读 | `blk_read_cached()` → `read_sectors()` → `read_cached_sector()` | 命中时直接复制。未命中时调用 `dev->read_sector` 填充缓存，再复制到目标缓冲区。 |
| 写 | `blk_write()` → `write_sector_locked()` → `dev->write_sector` | `write_sector()` 先复制到驱动缓冲区，再提交 `VIRTIO_BLK_T_OUT`。设备读取数据并回写状态。 |
| 刷新 | `blk_flush()` → `dev->flush` | 提交 `VIRTIO_BLK_T_FLUSH`，扇区号为 0，请求头直接链接到 1 字节状态。 |

驱动用 `submit_request()` 填写小端请求头。读写请求在请求头和状态之间带有 512 字节数据。`virtq_add()` 发布描述符链，`virtio_mmio_notify()` 通知设备。调用线程轮询 `virtq_pop()`，检查完成项、设备复位标志、返回长度和状态。读取成功时设备写回 513 字节，写入和刷新成功时各写回 1 字节。

队列使用驱动常驻的 DMA 缓冲区。调用者只需提供足够的内核缓冲区。地址转换、设备可见的内存顺序和 MMIO 访问见 [drivers/virtio/mmio.c](../../drivers/virtio/mmio.c)、[include/minux/io.h](../../include/minux/io.h) 和 [arch/riscv/include/asm/io.h](../../arch/riscv/include/asm/io.h)。

## 3. 块设备能提供的保证

后端在发布设备前清零设备对象，填写容量、只读标志和读写回调，支持刷新时再设置 `flush`。

```c
int blk_read(struct block_device *dev, u64 sector, size_t count, void *dst);
int blk_read_cached(struct block_device *dev, u64 sector, size_t count, void *dst);
int blk_write(struct block_device *dev, u64 sector, size_t count, const void *src);
int blk_flush(struct block_device *dev);
```

接口声明见 [include/minux/block.h](../../include/minux/block.h)，范围检查、缓存及锁见 [block/block.c](../../block/block.c)。

| 项目 | 源码中的行为 |
|---|---|
| 寻址和粒度 | `u64 sector` 从 0 开始，`size_t count` 以连续扇区计数。最小非空传输为一个 `BLK_SECTOR_SIZE`，当前固定 512 字节。接口没有物理扇区大小或原子写入单位字段。 |
| 容量 | `dev->sectors` 是探测时取得的扇区总数。非空访问的最后一个合法扇区为 `sectors - 1`。换算字节容量前需检查乘法溢出。 |
| 范围 | 设备和读回调必须有效，非零请求要求有效缓冲区。`valid_range()` 检查 `count <= SIZE_MAX / BLK_SECTOR_SIZE`、`sector <= dev->sectors` 和 `count <= dev->sectors - sector`。允许盘尾零长度请求。 |
| 可写性 | `blk_write()` 在范围校验后检查 `read_only` 和 `write_sector`。只读或缺少写回调返回 `-EROFS`，合法的零长度写也遵守此规则。 |
| 同步方式 | 读写按扇区提交，刷新按设备提交。所有请求共用设备锁，同一设备一次只有一个在途请求。调用者等待完成后取得返回值。 |
| 锁与原子性 | 每个扇区各自获取和释放 `dev->lock`。这会串行化同一设备对象上的单次扇区操作，多扇区调用之间可交错。接口未承诺单扇区掉电原子性。 |
| 返回值 | 完整成功为 0，失败为负 errno。中途失败立即停止，接口只返回错误码。前面的扇区可能已写入，读缓冲区也可能只更新了前缀。 |

### 缓存、刷新与持久性

每台设备有 8 个直接映射的读缓存槽，按 `sector % BLK_CACHE_SLOTS` 选槽，命中还要核对有效位和完整扇区号。`blk_read()` 绕过缓存，读出的数据不会更新缓存。`blk_read_cached()` 在未命中时先使槽失效，成功后才发布新内容。

`blk_write()` 每次都调用后端。若同一扇区已缓存，先失效，成功后用新数据更新，失败后保持失效。未命中的写入不会填充新槽。块层没有等待回写的脏扇区，也没有供外部写入者调用的整盘缓存失效接口。绕开块层修改介质可能导致缓存读返回旧内容。

`blk_write()` 返回 0 表示整批扇区的写请求都已完成。MXFS 可在多次成功写入后显式调用一次 `blk_flush(dev)`。它持有设备锁，等后端确认此前已完成的写入持久化后才返回 0。刷新失败时，调用者应向上层报告错误，此前写入的持久化状态未知。

如果元数据必须在数据持久化后才能发布，先写完数据并成功刷新，再写元数据。要向调用者确认元数据也已持久化，需再次刷新。VFS 和系统调用尚未提供 `fsync`、`fdatasync` 或卷同步入口。

正常关机时，`prepare_shutdown()` 关闭本地中断并调用 `task_shutdown_files()` 释放任务文件引用，随后刷新 TTY 输出。该路径缺少可报告错误的文件系统同步步骤。源码见 [kernel/syscall.c](../../kernel/syscall.c)、[kernel/task.c](../../kernel/task.c) 和 [drivers/virtio/blk.c](../../drivers/virtio/blk.c)。

### 错误传播

| 触发条件 | 返回值与后续状态 |
|---|---|
| 参数非法、越界或长度溢出 | 块层返回 `-EINVAL`，整段请求在访问设备之前被拒绝。 |
| 设备报告只读或缺少写回调 | 块层返回 `-EROFS`，不调用后端。 |
| 缺少 `flush` 回调或设备返回 `VIRTIO_BLK_S_UNSUPP` | 返回 `-ENOTSUP`。缺少回调时块层直接返回。 |
| VirtIO 请求返回 I/O 错误 | 返回 `-EIO`，队列仍可处理后续请求。 |
| 完成项非法、成功长度不符或设备要求复位 | 驱动通过 `virtio_mmio_fail()` 标记传输失败，返回 `-EIO`。 |
| 轮询超过约 2 秒 | 首次返回 `-ETIMEDOUT` 并停用队列。驱动保留 DMA 区，后续提交返回 `-EIO`。已缓存的数据仍可能命中。 |

通用层没有自动重试、回滚或报告已完成扇区数的机制。超时后设备可能仍有未完成的 DMA。上层处理失败时要考虑已写前缀和失败扇区的实际状态。相关分支见 [blk.c](../../drivers/virtio/blk.c) 和 [mmio.c](../../drivers/virtio/mmio.c)。

## 4. VFS 接入约定

### 挂载和所有权

Minux 目前由内核直接调用文件系统入口。VFS 接收根 inode 和释放回调。现有代码中没有按文件系统名登记的通用注册表，也没有将设备路径自动关联到挂载的用户态入口。可对照 [include/minux/fs.h](../../include/minux/fs.h)、[fs/vfs.c](../vfs.c)、[fs/proc/proc.c](../proc/proc.c) 和 [tests/test_rootfs.c](../../tests/test_rootfs.c) 的 `test_mount_fixture()`。

1. 文件系统负责从给定介质取得可用的根目录 inode，维护实例私有状态，并处理失败时的清理。`struct vfsmount` 管理挂载树，未提供底层设备指针或通用卷私有数据字段。
2. `vfs_mount_root(root, release, out)` 建立根挂载，`vfs_set_root()` 发布根路径。子挂载通过 `path_walk()` 取得已有目录，再调用 `vfs_mount(mountpoint, root, release)`。正式镜像的根目录清单见 [Makefile](../../Makefile) 和 [arch/x86_64/Makefile](../../arch/x86_64/Makefile)。
3. VFS 用 `lookup` 判断目录。根和挂载点均需提供目录查找，动态挂载点受限，重复挂载到同一位置返回 `-EEXIST`。挂载成功后 VFS 接管根，失败时调用者负责释放。
4. `vfs_umount_tree()` 从子挂载向上摘除 dentry，调用各实例的 `release(root)`。接口和释放回调都返回 `void`，当前没有面向活跃挂载的引用排空检查或同步错误返回通道。销毁前要处理仍在使用的文件和任务路径。

### inode 和文件操作

VFS 通过 `struct inode` 中的函数指针调用文件系统。目录项、挂载位置和打开文件分别由 `struct dentry`、`struct path` 和 `struct file` 表达。下表列出各项能力对应的约定，具体实现范围可按需求确定。

| 能力 | 关键接口与调用约定 |
|---|---|
| 路径查找 | `lookup(dir, name, len, out)` 接收一个分量和长度，成功返回 0 并填入 inode，缺失返回 `-ENOENT`。名字按长度处理。VFS 处理绝对路径、相对路径、`.`、`..` 和挂载穿越。`VFS_PATH_MAX` 为 128，包含结尾 NUL。 |
| 目录枚举 | `sys_getdents64()` → `vfs_iterate()` → `iterate(dir, ctx)`。后端从 `ctx->pos` 续读，通过 `ctx->actor` 提交名字、长度、下一位置、ino 和类型，负责提供 `.`、`..`。回调拒绝当前项时保留其位置，避免下一批漏项。见 [ramfs_iterate()](../ramfs/ramfs.c)。 |
| 文件内容 | 普通文件提供 `read`，可写文件提供 `write`。参数是字节偏移、内核缓冲区和长度，返回实际字节数或负 errno。VFS 按 `inode->size` 限制读取并处理 EOF。写入扩展后应同步更新可见大小，检查偏移和长度溢出。 |
| 创建与截断 | `create` 和 `mkdir` 返回新 inode。`mkdir` 接收 mode，`create` 只接收父目录、名字、长度和输出指针。`O_TRUNC` 对已有文件调用 `truncate(node)`，接口只表达截到零。缺少对应写操作时 VFS 可返回 `-EROFS`。 |
| 删除和改名 | `unlink`、`rmdir`、`rename` 接收已查到的对象，改名目标可以为空。VFS 检查挂载边界、目录环、类型及 `RENAME_NOREPLACE`，跨挂载返回 `-EXDEV`。底层需检查实际目录内容并维护链接数，成功后 VFS 才更新缓存。 |
| 元数据 | 维护 `ino`、`mode`、`nlink`、`size`。VFS 用挂载实例编号填写 `st_dev`，默认按页大小报告 `st_blksize`，普通文件按长度向上取整为 512 字节单位的 `st_blocks`。可选 `getattr` 补充实际统计值。 |
| 生命周期 | VFS 维护 `open_refs`，文件及任务路径均可能持有引用。`inode_maybe_evict_locked()` 在 `nlink` 和 `open_refs` 都归零时调用可选的 `evict`。已打开文件在删除名字后仍可访问。最后引用释放和整个挂载销毁是两个回收时机。 |

路径查找先查父目录与名字对应的 dentry，未命中才调用 `lookup`。VFS 以 inode 指针比较同一对象和检查祖先环。文件系统应保证同一挂载中可见对象的身份稳定，所有引用观察到一致的大小和链接数。普通缓存项可长期持有 inode 指针。动态项另有 `revalidate` 和 `vfs_invalidate_child()` 机制。源码见 [fs/dcache.c](../dcache.c)、[fs/dcache.h](../dcache.h) 和 [fs/vfs.c](../vfs.c)。

普通文件的读写回调接收内核地址，流设备的 `stream` 直接处理用户地址。可选的 `snapshot` 为每次打开生成独立内容，由 `vfs_close()` 释放。现有 inode 接口缺少逐文件同步回调，`evict` 也返回 `void`。若最后一次引用释放时出现存储错误，当前回调签名无法将该错误传回关闭文件的调用者。

### 执行上下文

普通文件系统调用按 `file->pos_lock` → 全局 `fs_lock` → `dev->lock` 的次序进入块设备。位置锁覆盖一次系统调用的分批传输，VFS 锁覆盖单次回调，设备锁覆盖单个扇区。独立打开的文件有各自的位置锁，不能据此推断大写入的所有分批操作是原子的。

这些自旋锁通过 `spin_lock_irqsave()` 关闭本地中断，持锁期间禁止调度。当前轮询驱动可以在该上下文完成请求，但慢盘或连续超时会延长关中断时间。若后端需要睡眠或依赖本地完成中断，须先解决调用上下文与锁的约束。回调内再次进入获取同一 `fs_lock` 的 VFS 接口会导致死锁。[include/minux/spinlock.h](../../include/minux/spinlock.h) · [fs/fdtable.c](../fdtable.c) · [fs/vfs.c](../vfs.c) · [block/block.c](../../block/block.c)

## 5. 可复用能力与待补条件

| 目标 | 可直接复用 | 仍需明确或补充 |
|---|---|---|
| 访问给定设备 | `struct block_device`、容量和只读标志、范围检查、同步 I/O、扇区缓存、RISC-V virtio-blk | 字节范围到扇区的安全换算、卷范围验证和共享扇区的更新协调。若只使用整盘，可直接传设备指针。多盘选择、分区和设备独占需另行处理。 |
| 跨架构运行 | 两端共用系统调用、VFS 和 `blk_*`。可用内存模拟盘验证通用逻辑 | x86-64 需要运行期存储驱动、设备探测接线和可写测试介质，才能验证真实的跨架构磁盘互读。 |
| 挂载与文件访问 | 根及子挂载、路径遍历、dentry 缓存、fd 表、用户复制、目录枚举、stat、引用计数 | 文件系统需认可或拒绝介质，建立实例及 inode，落实回调、只读行为、资源回收和损坏输入检查。挂载失败的返回策略与设备选择由接入方确定。 |
| 持久化与故障处理 | 同步读写、显式刷新、跨启动读回、写入和刷新错误传播 | 确定文件系统同步时机、元数据更新顺序、部分写入和超时后的恢复策略。 |
| 并发和延迟 | 共享文件位置锁、VFS 锁和每设备锁 | 评估单次回调的 I/O 数量、关中断时长及能否等待。需要可睡眠后端时，重新审视启动阶段与持锁边界。 |

跨架构复用还涉及整数表示。[include/minux/byteorder.h](../../include/minux/byteorder.h) 提供显式字节序转换，[include/minux/limits.h](../../include/minux/limits.h) 提供整数边界。VFS 的 `size_t`、`long` 和可含指针的内存对象受内核 ABI 约束。后续验证介质互读时，需要单独核对整数宽度、字节序、对齐和越界处理。

### 现有验证能回答的问题

* [tests/test_block.c](../../tests/test_block.c) 的 `test_memory_block()` 可核对越界、缓存冲突、后端调用次数、失败扇区发生变化及多扇区部分成功。`test_virtio_block()` 通过 QEMU 的可写盘、只读盘和 `blkdebug` 故障盘验证驱动。镜像由 [tools/mkblockimage.py](../../tools/mkblockimage.py) 生成，宿主机通过 [tests/test_uart_irq.py](../../tests/test_uart_irq.py) 核对写入扇区和相邻数据。
* [tests/runner.c](../../tests/runner.c) 调用 `test_mount_fixture()`，将独立 ramfs 挂到自测专用的 `/disk`。[tests/test_rootfs.c](../../tests/test_rootfs.c) 和 [tests/user/dirs.c](../../tests/user/dirs.c) 可用于核对路径、目录游标、文件位置及跨挂载点语义。这里的文件数据保存在内存中。
* `make test` 在写入后显式刷新，关机后由宿主机核对整盘。第二个 QEMU 进程用同一镜像启动，`minux.test=block-readback` 直接读回写入扇区和两侧相邻扇区。故障盘单独注入一次刷新错误，核对 `-EIO` 和后续刷新成功。跨启动测试覆盖正常关机，突然断电时的恢复需要单独验证。

以上约束来自 Minux 当前调用方和设备后端。512 字节描述块层传输单位，VFS 的页大小描述默认统计值。两者都给后续 MXFS 的磁盘格式和内部算法保留了选择空间。
