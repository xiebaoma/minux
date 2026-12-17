# FDT（扁平设备树）

## 1. 它是什么，有什么用

**FDT（Flattened Device Tree，扁平设备树）** 是一种用来描述机器硬件配置的二进制格式，内存里的那份二进制数据通常叫 **DTB（Device Tree Blob）**。

在 RISC-V / ARM 等平台上，很多基础硬件（物理内存范围、CPU 核数、串口、中断控制器、MMIO 外设）无法像 PCIe 那样靠总线枚举出来。与其把板子地址写死在内核代码里，不如由固件（如 QEMU + OpenSBI）在启动时把描述当前机器的 DTB 放进内存并交给内核，内核按图索骥即可：

- **逻辑上是一棵树**：根节点 `/` 下面挂着 `/memory`、`/cpus`、`/chosen`、`/soc` 等节点，每个节点包含若干 `key = value` 属性（例如 `reg` 表示物理地址和长度，`compatible` 表示设备型号）。
- **物理上是连续字节块**：内核刚启动时连内存分配器都没有，建不了动态指针树，所以设备树被“拍扁”成一块连续的**大端（Big-Endian）**字节流，方便在启动最早期直接顺序扫描。

## 2. DTB 的二进制结构

一份标准 DTB 由 4 个连续区块组成，所有偏移量都是相对 DTB 起始地址的字节数：

```text
偏移 0
+--------------------------------------+
| Header（40 字节）                    | magic(0xd00dfeed)、totalsize、版本号、各区块偏移与长度
+--------------------------------------+ off_mem_rsvmap（8 字节对齐）
| 内存保留表（Memory Reservation）      | 若干 <u64 物理地址, u64 长度>，以全零项 <0, 0> 结尾
+--------------------------------------+ off_dt_struct（4 字节对齐）
| 结构区（Structure Block）            | Token 流：BEGIN_NODE / PROP / END_NODE / NOP / END
+--------------------------------------+ off_dt_strings
| 字符串区（Strings Block）            | 所有属性名以 '\0' 结尾集中存放，属性通过偏移索引
+--------------------------------------+ totalsize
```

读代码前只需要记住两个容易绕晕的规范细节：

1. **cell 与 `reg` 解码**：设备树里 1 个 **cell = 4 字节大端整数**。节点的 `reg` 属性存放一组或多组 `<起始地址, 长度>`，但地址和长度各自占几个 cell，**由该节点的父节点**的 `#address-cells` 和 `#size-cells` 决定（缺省分别为 `2` 和 `1`）。例如 QEMU `virt` 根节点把两者都设为 `2`，于是内存节点的 `reg = <0 0x80000000 0 0x08000000>` 表示 `[0x80000000, 0x88000000)`，即 128 MiB。
2. **两处“保留内存”**：RAM 节点给的是整段物理内存范围（包含固件、内核和 DTB 自身，不能直接全当空闲页）。固件可以通过**两处**声明不可动用的区域：Header 指向的**内存保留表**，以及树里的 **`/reserved-memory` 子节点**（QEMU/OpenSBI 目前把 M 模式固件占用区放在后者）。两处都需要登记进保留区。

## 3. Minux 的实现细节

Minux 将 FDT 处理拆成三层：**通用解析器**（不关心业务）→ **架构早期启动扫描**（提取内存、CPU、命令行）→ **平台设备探测**（提取 `/soc` 外设）。

### 3.1 底层解析器（无动态内存分配）

实现在 [include/minux/fdt.h](../include/minux/fdt.h) 和 [lib/fdt.c](../lib/fdt.c)，只提供 4 组只读接口：

| 接口 | 作用 |
|---|---|
| `fdt_check_header()` | 校验魔数、v17 兼容版本、各区块偏移/长度/对齐，输出 `total_size`。 |
| `fdt_walk()` | 顺序扫描结构区 Token 流，遇到节点开始/结束和属性时触发回调；属性值指针直接指向原 DTB 内存（零拷贝）。 |
| `fdt_walk_reservations()` | 遍历 Header 指向的内存保留表，对每段 `<address, size>` 调用回调。 |
| `fdt_read_u32()` / `fdt_read_cells()` | 按大端安全读取 1 或 2 个 cell，拼成 `u32` / `u64`。 |

### 3.2 启动期解析流程（两次扫描，分页前完成）

整个流程发生在开启分页前，直接按物理地址访问 DTB：

```text
OpenSBI (a0=hartid, a1=dtb_pa)
  │
  ▼  arch/riscv/head.S
设启动栈、清零 .bss，传入内核镜像物理范围 (a2, a3)
  │
  ▼  arch/riscv/boot.c :: riscv_boot_kernel()
1. 校验 DTB 头部，先将内核镜像与 DTB 自身加入 boot_memblock 保留区
2. 第 1 次 fdt_walk()：提取平台标识、命令行、CPU、RAM、/reserved-memory
3. fdt_walk_reservations()：补齐 Header 保留表中的区间
  │
  ▼  arch/riscv/virt.c :: virt_probe_devices()
4. 第 2 次 fdt_walk()：扫描 /soc 外设与 /chosen/stdout-path，填充外设、控制台与 PLIC
  │
  ▼  riscv_paging_init() → riscv_paging_finish() → start_kernel()
5. 收集早期 MMIO 并建立 Sv39 页表、切到高半地址；此后内核不再访问 DTB
```

两轮扫描各自提取的内容如下：

- **第 1 轮（[arch/riscv/boot.c](../arch/riscv/boot.c)）—— 内存、CPU 与基础引导信息**
  - `/`：读取平台名 `model`（写入 `boot_hwinfo`）及根节点 `#address-cells` / `#size-cells`。
  - `/chosen`：读取 `bootargs`（内核命令行）以及可选的 `linux,initrd-start/end`（若存在则记录到 `boot_hwinfo.initramfs` 并在 `boot_memblock` 中保留）。
  - `/cpus`：读取 `timebase-frequency`（存入架构私有结构 `virt_boot`）和各 `cpu@*` 的 `reg`（hartid），写入 `boot_hwinfo.cpus[]` 并标记 `boot_cpu`。
  - `/memory` / `/memory@*`：将启用节点的 `reg` 加入 `boot_memblock` 的 RAM 表。
  - `/reserved-memory/*`：将启用的静态保留区 `reg` 加入 `boot_memblock` 的保留表；随后再由 `fdt_walk_reservations()` 合并头部保留表中的区间。

- **第 2 轮（[arch/riscv/virt.c](../arch/riscv/virt.c)）—— QEMU `virt` 平台外设**
  - 校验 `/soc` 的 `#address-cells`、`#size-cells` 与空 `ranges`（无地址转换）。
  - 遍历 `/soc/*` 启用节点，按 `compatible` 识别设备并记录 MMIO 区间：
    - `sifive,plic-1.0.0`：解析基址、`phandle`、`riscv,ndev` 和 `interrupts-extended`（查找 cause=9 确定 S 模式上下文编号），写入架构私有的 `virt_boot.plic`。
    - `ns16550a`（串口）、`virtio,mmio`（块设备/网卡槽位）、`google,goldfish-rtc`（RTC）：登记到 `boot_hwinfo.devices[]`（前两类标记 `early_map = true`，开机即映射；RTC 不做早期映射）。
    - `pci-host-ecam-generic`：解析 ECAM 基址、`bus-range` 和 `linux,pci-domain`，登记到 `boot_hwinfo.pci_hosts[]`（同样不做早期映射）。
  - **延后绑定中断与控制台**：DTB 中外设节点可能排在 PLIC 节点之前，因此遍历时先把每个设备的 `interrupts` / `interrupt-parent` 暂存下来，等整棵树扫完拿到 `plic->phandle` 后再统一校验并挂载 `HW_RES_IRQ`；最后优先选 `/chosen/stdout-path` 指向的串口（否则回退到首个 `ns16550a`）作为 `boot_hwinfo.console`。

### 3.3 FDT 的生命周期边界

所有从 FDT 提取出来的数据都会在分页前**抄录**到 `.bss` 里的三个静态结构中：

- `boot_memblock`：物理 RAM 与保留区区间表，供启动页表分配和后续 `buddy_init()` 使用（见 [物理内存管理](MM.md)）。
- `boot_hwinfo`：跨架构硬件信息（命令行、CPU、控制台、平台设备、PCIe 主桥），供 `start_kernel()` 与通用子系统消费（见 [统一硬件信息抽象](HWINFO.md)）。
- `virt_boot`：RISC-V 私有参数（PLIC 详情、`timebase_frequency`）。

这三个结构里**只保存数值、物理区间和定长字符串，不持有指向原始 DTB 内存的指针**。开启 Sv39 分页并撤销低地址恒等映射后，通用内核完全不依赖 FDT。

## 4. 当前限制与约定

- **区块顺序与版本**：`fdt_check_header()` 要求 DTB 兼容 v17，且区块严格按 `Header → 内存保留表 → 结构区 → 字符串区` 排列。
- **Cell 宽度与地址转换**：`reg` 的地址和长度各仅支持 1 或 2 个 cell（不超过 64 位）；`/reserved-memory` 和 `/soc` 若带有非空 `ranges`（需要总线地址转换），启动时直接 `panic`。
- **动态保留区未支持**：`/reserved-memory` 子节点目前只支持静态 `reg`；若启用且只有 `size` 没有 `reg`，会打印节点名并 `panic`（两者同时存在时按规范以 `reg` 为准）。`no-map` 与 `reusable` 目前统一从空闲页扣除。
- **单核启动假设**：`virt_probe_devices()` 当前限定 `hartid == 0`，且 `fdt_walk()` 回调不带上下文参数，依赖单核顺序扫描静态状态。

## 5. 验证

- **解析器单测**（[tests/test_fdt.c](../tests/test_fdt.c)）：在内存中构造最小合法及各类畸形 DTB，覆盖头部校验、大端 cell 解码、结构区遍历与保留表解析。
- **平台集成校验**（[arch/riscv/tests/test_hwinfo_riscv.c](../arch/riscv/tests/test_hwinfo_riscv.c)）：在 QEMU `virt` 启动后核对由 FDT 写入 `boot_hwinfo` 的平台名、CPU、控制台、外设与 PCIe 主桥信息。
