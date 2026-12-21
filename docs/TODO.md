# minux TDOD

* 想到啥就会记录下来
 
/disk/bin/child 感觉没什么用，不应该存在

/tmp/fd-demo 感觉没什么用，不应该存在

C语言编译器

riscv 为什么要遍历两次FDT

CONFIG_* 删除

系统内存检测

cat init 在 Mac 串口卡死

日志

x86 的磁盘持久化

页表的分裂/合并

ECAM 需要 256MB 的地址空间，可不可以按需分配

ioremap/iounmap

已经调整了启动顺序，但是目前 x86_acpi_init()、scan_pci()、igc_probe_boot() 还在用 boot_tables[]，还没消耗 Buddy 的任何页。
