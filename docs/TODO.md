# minux TDOD

* 想到啥就会记录下来

# 内核

ECAM 需要 256MB 的地址空间，可不可以按需分配

riscv 为什么要遍历两次FDT

task 按照优先级进行调度

## 文件系统

/disk/bin/child 感觉没什么用，不应该存在

/tmp/fd-demo 感觉没什么用，不应该存在

日志

x86 的磁盘持久化

## 内存

系统内存检测

页表的分裂/合并

x86 PML4[385...511] 空闲

map_boot_leaf() 和 map_runtime_leaf() 的差异

## 用户程序

C语言编译器

在 G31XC-N100 与 Mac 串口上复测 `cat init` 和发送中按 Ctrl-C。中断发送已通过 [x86-64 QEMU 回归](BUILD.md#x86-64)。

## 网络

sk_buff 的数据要拷贝到网卡驱动的 buffers,能不能减少一次拷贝

网卡 IOMMU 还没有具体实现

net 只做了收包两级队列,没有做发送队列

现在的网卡驱动是轮询的方式判断是否有数据，是否应该改成 中断 或者 轮询+中断
