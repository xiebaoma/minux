# 跨架构统一硬件信息抽象（`hwinfo`）

## 目的与分层

Minux 需要同时支持 RISC-V（OpenSBI + FDT）和 x86-64（UEFI + ACPI + PCIe）等不同架构。为了避免通用内核代码（`init/`、`kernel/`、`mm/`、`fs/`、`net/`、`tests/` 及跨架构驱动）直接依赖某一种固件格式，硬件信息发现分为两层：

1. **架构早期发现层（`arch/*`）**：
   - RISC-V：由 [arch/riscv/boot.c](../arch/riscv/boot.c) 与 [arch/riscv/virt.c](../arch/riscv/virt.c) 在分页前解析 DTB。
   - x86-64：`BOOTX64.EFI` 在 `ExitBootServices()` 前记录原始 UEFI 内存图、ACPI RSDP、内核和引导数据占用的物理区间，通过 [x86_boot_info](../arch/x86_64/boot.h) 传给早期内核。内核按固件给出的描述符步长读取内存图，建立分页映射后校验 RSDP，查找 MADT、HPET 以及可选的 MCFG 和 DMAR，并在进入 `start_kernel()` 前登记通用硬件信息。
2. **统一硬件信息层（`boot_memblock` + `boot_hwinfo`）**：
   - 物理内存与保留区继续由 [memblock.h](../include/minux/memblock.h) 的 `boot_memblock` 承载（`MEMBLOCK_MAX_REGIONS` 已扩容至 128，适配实机 UEFI 内存图）。
   - 平台标识、命令行、CPU 拓扑、主控制台资源、平台设备资源与 PCIe 主桥窗口由 [hwinfo.h](../include/minux/hwinfo.h) 与 [hwinfo.c](../kernel/hwinfo.c) 中的 `boot_hwinfo` 承载。

`boot_hwinfo` 位于内核 `.bss`，在进入通用 `start_kernel()` 前填写完毕。字段只保存数值、定长字符串与物理区间，切换分页映射后仍可直接读取。RISC-V 在开启分页前解析 DTB，x86-64 在建立内核页表后解析 ACPI。

## 边界取舍与 Linux 对照

参照 Linux 的做法，只把**通用内核或跨架构子系统真正消费的硬件信息**放入统一数据结构：

| 类别 | Minux 统一抽象 | Linux 对应概念 |
|---|---|---|
| 物理 RAM 与保留区 | `boot_memblock` | `memblock` |
| 内核命令行 | `boot_hwinfo.cmdline`、`hwinfo_cmdline_get()` | `boot_command_line` / `early_param` |
| CPU 拓扑 | `boot_hwinfo.cpus[]`、`boot_cpu` | `cpu_possible_mask` / `boot_cpu_physical_apicid` |
| 通用设备资源 | `struct hw_resource`（`MMIO` / `PIO` / `IRQ`） | `struct resource`（`IORESOURCE_MEM` / `IO` / `IRQ`） |
| 平台设备 | `boot_hwinfo.devices[]`、`hwinfo_find_device()` | `platform_device` / `fwnode` |
| PCIe 主桥配置空间 | `boot_hwinfo.pci_hosts[]`（ECAM / Legacy） | ACPI `MCFG` / `pci-host-ecam-generic` |

**不放入 `boot_hwinfo` 的部分**：中断控制器与时钟硬件的架构私有细节（如 RISC-V PLIC 的 `s_context`/`ndev`、`timebase-frequency`，以及 x86-64 ACPI `MADT` 中的 LAPIC/I/O APIC 地址与中断覆盖项）。这些细节保留在 `arch/*` 私有结构中，通过行为接口（如 [timer.h](../include/minux/timer.h) 与 [irq.h](../include/minux/irq.h)）向通用内核暴露能力。

## FDT 与 UEFI/ACPI 的字段映射

| `boot_hwinfo` 字段 | RISC-V（QEMU `virt` FDT） | x86-64（UEFI + ACPI） |
|---|---|---|
| `fw_type` | `HW_FW_FDT` | `HW_FW_UEFI_ACPI` |
| `model` | 根节点 `model`（`"riscv-virtio,qemu"`） | ACPI 根表的 OEM Table ID |
| `cmdline` | `/chosen/bootargs` | 引导器读取可选的 `EFI/BOOT/MINUX.CFG`，通过 `x86_boot_info.cmdline` 传递 |
| `kernel` / `firmware_blob` | 内核镜像物理区间 / DTB 物理区间 | ELF 加载区间 / 已校验的 ACPI RSDP 物理区间 |
| `initramfs` | `/chosen/linux,initrd-start..end`（可选） | 内置 initramfs 随内核镜像加载，外部 initramfs 未设置 |
| `cpus[]` / `boot_cpu` | `/cpus/cpu@*`（`hw_id` 为 `hartid`） | 目前登记启动 CPU 的 Local APIC ID |
| `console` | `/soc/serial@10000000`（`ns16550a`，MMIO，IRQ 10） | COM1（`ns16550`，PIO `0x3f8`，I/O APIC 中断收发，IRQ 资源记录实际 GSI） |
| `devices[]` | UART、8 个 `virtio-mmio` 槽、`goldfish-rtc` | COM1 |
| `pci_hosts[]` | `/soc/pci@30000000`（ECAM `seg=0`, `bus 0..255`） | ACPI `MCFG` 的 segment、总线范围与 ECAM 物理窗口 |

## 早期 MMIO 映射策略

每个 `hw_device_info` 带 `early_map` 标记。RISC-V 在开启分页前通过 `hwinfo_collect_early_mmio()` 收集启动期立即需要的设备 MMIO（UART 与 `virtio-mmio` 槽位，加上架构私有的 PLIC），`rtc` 和 PCIe ECAM 窗口可在运行期通过 `ioremap()` 按需映射。两个架构在创建用户根表前建立独立的 I/O 虚拟地址窗口，共享 [mm/ioremap.c](../mm/ioremap.c) 中的地址分配与映射管理。

RISC-V 的 Sv39 I/O 窗口为 `0xffffffff80000000` 起的 1 GiB，RAM 线性映射范围为 254 GiB。MMIO 页的内存属性由平台 PMA 决定，映射仅允许内核读写。x86-64 通过 PAT 选择 UC 属性映射设备。ACPI 表按只读、NX 映射，解析完释放。LAPIC、HPET 和负责 COM1 的 I/O APIC 保留 UC 映射，COM1 串口寄存器通过 PIO 访问。

### x86-64 PCIe 枚举

ACPI MCFG 中的 ECAM 基址相对于总线 0，[ACPI 解析代码](../arch/x86_64/acpi.c) 将其转换为 `bus_start` 对应的物理地址，窗口大小为 `(bus_end - bus_start + 1) * 1 MiB`。`hwinfo_add_pci_host()` 检查窗口长度、对齐、地址溢出及总线和物理区间重叠。缺少有效 MCFG 时，内核报告原因并继续初始化其他平台设备。

[PCI 枚举代码](../drivers/pci/pci.c) 通过 `ioremap()` 映射整个 ECAM 窗口。主桥持有该 UC 映射，供枚举和后续驱动访问配置空间。VA、PA 同时对齐的完整 2 MiB 区间使用大页。每个功能拥有 4 KiB 配置空间，依次由总线号、设备号和功能号确定偏移。枚举从窗口的起始总线出发，通过桥的 secondary bus 访问下一级总线，并检查窗口中的其他总线，以覆盖固件配置的多个根总线。`pci_device` 保存 BDF、设备 ID、类代码、桥的总线号、BAR 地址和 PCI PM、MSI、MSI-X、PCIe 能力偏移。

通用枚举沿用固件分配的 BAR 地址，以只读方式解析 I/O、32 位和 64 位内存 BAR。 [Linux PCI 主桥与 ACPI](https://docs.kernel.org/PCI/acpi-info.html)

I226-V（`8086:125c`）由 [igc 驱动](../drivers/net/igc.c) 在枚举后探测。`pci_probe_mem_bar_size()` 在设备处于空闲、地址解码关闭时，对目标 BAR 写全 1 取得长度掩码，恢复固件分配的 BAR 地址后再恢复 PCI Command。BAR0 经 `ioremap()` 映射为 UC，驱动开启 PCI Command 的 Memory Space 位，从 RAL0（`0x5400`）和 RAH0（`0x5404`）读取 MAC 地址，并从 STATUS（`0x0008`）读取链路状态、速率及双工模式。探测结束后用 `iounmap()` 释放 BAR0 映射，成功探测后的设备保持内存空间访问开启，并选中首张探测到的控制器供后续初始化使用。 [Linux igc 驱动代码](https://github.com/torvalds/linux/tree/master/drivers/net/ethernet/intel/igc)

### x86-64 I226-V 轮询收发与 DMA

在启用直接物理地址 DMA 前，[ACPI 解析代码](../arch/x86_64/acpi.c) 解析可选的 `DMAR` 表，逐个以只读方式映射其 DRHD 描述的 VT-d 单元并检查 `GSTS.TES` 位，确保 DMA 重映射处于关闭状态且不改写固件配置。若存在异常 `DMAR`、`IVRS` 或任意开启转换的 VT-d 单元，则拒绝启用直接 DMA。

`igc_init_boot()` 在 `platform_init_irqs()` 准备好单调时钟后初始化选中的首张 I226-V（`0000:01:00.0`）：

- **复位与中断屏蔽**：保留 BAR0 的 UC 映射，关闭 PCI INTx/MSI/MSI-X 与网卡中断屏蔽寄存器（`IMS`/`EIMS=0`），完成设备与 PHY 复位（遵循固件 `MANC.BLOCK_PHY_RST`）并启动自动协商，恢复 `RAL0`/`RAH0` 中的 MAC 地址。
- **队列与 DMA 布局**：仅启用队列 0（禁用队列 1–3），收发各分配 64 槽高级描述符环（每项 16 字节、1 KiB 环）及 64×2 KiB 连续 DMA 缓冲区（支持 64 位物理地址，实机已覆盖 4 GiB 以上内存）。配置 `SRRCTL0` 为 2 KiB 单缓冲并启用 `DROP_EN`，配置 `RCTL` 剥离 FCS 与接收广播、配置 `TCTL` 自动补齐短帧，在 `mfence` 屏障后开启 PCI Bus Master 并写入 `RDT=63`（保留 1 槽区分空/满）。
- **轮询收发与恢复**：`igc_tx_submit()` 对不足 60 字节的帧补零后投递，63 个可用槽位占满时返回 `-EAGAIN`，断链时返回 `-ENETDOWN`。`igc_poll_tx()` 依据 `DD` 回写回收已完成槽位，并在断链滞留或发送超时时排空 DMA、复位 MAC 并重建收发环。`igc_poll_rx()` 拷贝完整单描述符帧（`DD|EOP`，最长 1514 字节）后立即重置描述符并推进 `RDT` 回收。运行期故障后保持 DMA 内存固定而不释放。

## 验证

- 通用接口单元测试与跨架构不变量检查见 [tests/test_hwinfo.c](../tests/test_hwinfo.c)。
- RISC-V QEMU `virt` 全字段精确校验见 [arch/riscv/tests/test_hwinfo_riscv.c](../arch/riscv/tests/test_hwinfo_riscv.c)。
- x86-64 QEMU `q35` 的 PCIe 回归见 [tests/test_qemu_x86.py](../tests/test_qemu_x86.py)。对照同一次启动的 QMP `query-pci`，检查 PCI 功能、桥拓扑、已分配 BAR 和两张网卡的能力链。
- G31XC-N100 I226-V 实机收发自测见 [arch/x86_64/tests/igc.c](../arch/x86_64/tests/igc.c) 与 [tools/igc_test.py](../tools/igc_test.py)（构建与运行步骤见 [BUILD.md](BUILD.md#i226-v-实机收发自测)）。实机验证了 VT-d `translation=off`、4 GiB 以上高内存 RX DMA、单帧补零、双向 512 帧连续收发、4 轮队列满 `-EAGAIN` 回绕及物理拔插恢复，串口统计与 Mac `tcpdump` 抓包逐帧核对一致。
- 通用启动入口 [init/main.c](../init/main.c) 在启动时通过 `hwinfo_dump()` 输出发现结果，自测模式解析也已改为直接消费 `boot_hwinfo.cmdline`。
