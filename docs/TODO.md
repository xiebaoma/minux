# minux TDOD

* 想到啥就会记录下来

## 内核

ECAM 需要 256MB 的地址空间，可不可以按需分配

riscv 为什么要遍历两次FDT

task 按照优先级进行调度

spinlock/mutex 两种锁

## 文件系统

x86 的磁盘持久化

VFS dentry 渐进式哈希扩容

virtio 的队列最多一个请求，能不能有多个

现在minux运行在qemu上，相当于是模拟出了一个虚拟的磁盘环境，是以扇区sector为单位写入的，一个扇区是512字节，并且当前只有一个一个的写入，然后minux都是以block 4096字节为单位读写的，那为什么不直接把扇区的大小调成4096字节呢，这不是更好吗，还是说这是硬件的限制

### mxfs

mxfs flush() 超时时间 2 秒，是不是有点少

整个 mxfs 实例一个 mutex ，肯定是不行的

extent block 二分后会造成一半空间的浪费

mxfs inode 缓存

mxfs 每次读写都需要加载 extent tree

mxfs 数据块，inode，bitmap，索引块 依次 flush 导致的数据不一致问题 

## 内存

系统内存检测

页表的分裂/合并

x86 PML4[385...511] 空闲

map_boot_leaf() 和 map_runtime_leaf() 的差异

## 用户程序

C语言编译器

## 网络

sk_buff 的数据要拷贝到网卡驱动的 buffers,能不能减少一次拷贝

网卡 IOMMU 还没有具体实现

net 只做了收包两级队列,没有做发送队列

现在的网卡驱动是轮询的方式判断是否有数据，是否应该改成 中断 或者 轮询+中断
