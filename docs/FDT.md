# FDT 早期读取

## 目的与启动顺序

OpenSBI 通过 `a0` 传入启动 hart 编号，通过 `a1` 传入 DTB 物理地址。`head.S` 建立启动栈、清零 BSS，并在 `a2`、`a3` 中传入内核镜像的物理起止地址，然后调用 `riscv_boot_kernel()`。

RISC-V 入口先安装异常入口，检查 DTB 头部，把内核镜像、DTB、RAM 与固件保留区登记到 `boot_memblock`，同时将平台型号、命令行、CPU 拓扑、控制台、平台设备与 PCIe ECAM 主桥等跨架构硬件信息写入统一的 `boot_hwinfo`。随后收集早期 MMIO，用同一张内存表分配并保留 Sv39 启动页表。切换到高地址栈并撤销低地址映射后，通用入口 `start_kernel()` 仅消费 `boot_memblock` 与 `boot_hwinfo`，不直接依赖 FDT。[统一硬件信息抽象](HWINFO.md) · [RISC-V 启动入口](../arch/riscv/boot.c) · [通用初始化](../init/main.c)

## 数据如何读取

DTB 是一块连续的扁平字节数据，不是已经展开的 C 节点树。头部包含总长度，以及内存保留表、结构区和属性名字符串区的偏移。结构区以 `FDT_BEGIN_NODE`、`FDT_PROP`、`FDT_END_NODE` 等 token 表示层级；属性名通过字符串区偏移取得，属性值仍指向原 DTB 内的字节。

| 接口 | 当前用途 |
|---|---|
| `fdt_check_header()` | 检查 magic、版本、区块偏移、长度与对齐。 |
| `fdt_walk()` | 顺序遍历结构区，通过回调报告节点开始、节点属性和节点结束。 |
| `fdt_read_u32()` / `fdt_read_cells()` | 按大端读取一个或两个 32 位 cell。 |
| `fdt_walk_reservations()` | 遍历由 64 位地址、64 位长度组成的内存保留表。 |

`reg` 中每组地址和长度各占多少 cell，由**该节点的父节点**的 `#address-cells` 和 `#size-cells` 决定。根节点缺少它们时，按规范默认使用 2 和 1。当前 QEMU `virt` 根节点使用 2 和 2；例如内存节点的 `reg = <0 0x80000000 0 0x08000000>` 表示 `[0x80000000, 0x88000000)`，即 128 MiB。

内存保留表与 `/reserved-memory` 是两处不同的数据来源。前者在 DTB 头部指定的独立区块中；后者是树中的节点。当前 QEMU/OpenSBI 把两段 M 模式固件占用区放在 `/reserved-memory` 下。RAM 节点描述的是物理 RAM 总范围，包含其中被固件和内核占用的地址；不能直接当作空闲页列表。

## v0.3 启动内存表

`boot_memblock` 参照 Linux 的 `memblock`，分别记录 RAM 和保留区。两张表都按地址排序，合并相邻或重叠的区间，每张表最多容纳 128 个区间（同时兼顾后续 x86-64 实机 UEFI 内存图）。表放在内核 BSS 中，属于内核镜像的保留范围。

- **RAM** 来自根节点下启用的 `memory` / `memory@...` 节点的 `reg`。
- **保留区** 来自启用的 `/reserved-memory` 子节点的静态 `reg`、FDT 头部指向的保留表、内核镜像和 DTB 自身。

`memblock_for_each_free_range()` 给出可交给页帧分配器的连续页帧区间。RAM 只计入完整页，保留区覆盖所有与它相交的页。`buddy_init()` 先用 `memblock_alloc_pages()` 分配并保留页描述符占用的内存，再接管剩余空闲页。启动日志从 memblock 读取 RAM 总页数，从 buddy 读取空闲页数，两者之差是保留页数。后续分配流程见[物理内存管理](MM.md)。

### 静态和动态保留区

静态 `reg` 直接给出物理起点和字节数。动态 `size` 给出要保留的字节数，由内核在启动时选定一段连续 RAM，还可以用 `alignment` 约束对齐、用 `alloc-ranges` 限定候选地址范围。两者同时存在时以 `reg` 为准。Minux 遇到启用且只有 `size` 的子节点会打印节点名并停机。 [Devicetree 规范](https://devicetree-specification.readthedocs.io/en/latest/chapter3-devicenodes.html#reserved-memory-child-nodes)

地址和长度分别支持 1 或 2 个 cell。启用的 `/reserved-memory` 若带非空 `ranges`，启动会报错停机。`no-map` 和 `reusable` 区域都从空闲页中扣除，映射和回收策略留待后续版本。解析器要求内存保留表、结构区、字符串区按此顺序排列。首次访问 `dtb_pa` 依赖启动链提供可读的物理地址，DTB 解析在开启分页前完成。

## 验证

在 QEMU `virt` 的 128 MiB、单 hart 配置下，`make test` 的启动日志包含 hart 0、`[0x80000000, 0x88000000)` 的 RAM，以及 OpenSBI 保留区。内核的 `fdt` 和 `memblock` 自测随完整回归一起运行，串口测试会逐段核对内核镜像、DTB 和固件声明的区间，确认它们都包含在 buddy 接管前的保留表中。[测试说明](../README.md#回归测试)
