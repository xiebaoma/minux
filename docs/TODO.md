/disk/bin/child 感觉没什么用，不应该存在

/tmp/fd-demo 感觉没什么用，不应该存在

C语言编译器

在 Minux 中，设计上希望通过统一层（boot_memblock 管物理内存，boot_hwinfo 管平台/CPU/设备信息）来屏蔽架构差异；但在当前代码实现上，RISC-V 已完整接入 boot_hwinfo，而 x86-64 仍停留在架构私有结构（x86_boot_info + x86_acpi_platform），只共用了 boot_memblock

riscv 为什么要遍历两次FDT

CONFIG_* 删除