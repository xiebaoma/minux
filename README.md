# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**v1.5 支持多级前台管道、单引号和双引号，以及 `wc -l`。** 当前支持 RISC-V 64，通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动。内核提供 Sv39 虚拟内存、私有匿名 `mmap`/`munmap`、抢占式调度、进程组、信号投递、可中断等待和 VFS。用户环境包含支持 Ctrl-C 的串口 TTY、自带 libc、shell，以及 `echo`、`cat`、`pwd`、`ls` 和 `wc`。

## 设计目标

- **平台**：RISC-V 64（RV64IMAC），首要目标机器为 QEMU `virt`
- **语言**：C（GNU C11），只在必要处使用汇编
- **架构**：宏内核。子系统划分和核心数据结构（`task_struct`、VFS、buddy 分配器等）参照 Linux
- **用户环境**：沿用 Linux RISC-V 系统调用 ABI，从零实现 Minux 的用户态 libc、命令和 shell，按程序实际需要逐步增加接口

## 构建依赖

| 组件 | 已验证版本 |
|---|---|
| RISC-V 交叉编译工具链（GCC + binutils） | GCC 16.2.0 / binutils 2.47 |
| QEMU（`qemu-system-riscv64`） | 11.1.3 |
| cpio | 支持 `-o -H newc`（macOS 系统自带） |
| e2fsprogs（宿主机制作和校验 ext2 镜像） | 1.47.4 |
| GNU Make | 3.81 及以上 |
| Python 3（生成磁盘镜像、运行集成测试） | 3.9 及以上 |

macOS（Homebrew）：

```bash
brew install qemu riscv64-elf-gcc python e2fsprogs
```

## 构建与运行

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

出现 `minux$ ` 提示符后，逐行输入下面的命令。最后一行应输出 `1`。

```text
cd /tmp
echo "hello Minux" | cat | wc -l > count
cat < count
```

shell 内建 `cd`，默认通过 `PATH=/bin` 查找命令，也可指定相对或绝对路径。管道各段都可以使用 `<` 和 `>`，脚本在 EOF 返回最后一条有效命令的状态，管道状态取自末段。`wc -l` 从标准输入统计换行符，末尾未换行的片段不计数。`/tmp` 中的文件只保留到本次运行结束，`/disk` 是只读 ext2。按 Ctrl-C 可中断整条前台管道，按 Ctrl-A 后再按 `x` 退出 QEMU。

| 命令 | 说明 |
|---|---|
| `make` | 构建内核 `build/minux.elf` 和只读 ext2 镜像 `build/disk.ext2` |
| `make run` | 构建并启动正式镜像 |
| `make test` | 构建自测镜像并运行完整回归测试 |
| `make debug` | 启动 QEMU 并在第一条指令前暂停，GDB 服务监听 `localhost:1234` |
| `make dump` | 生成反汇编文件 `build/minux.asm` |
| `make clean` | 清理构建产物 |

`make run` 默认选择 RISC-V，等价于 `make ARCH=riscv run`。工具链、链接脚本、QEMU 机型和汇编入口由 [RISC-V 构建配置](arch/riscv/Makefile) 选择。可用 `CROSS_COMPILE` 覆盖交叉工具链前缀。正式镜像在 `build/`，自测镜像在 `build/test/`。

## 测试

`make test` 先运行三项构建检查，再用同一个自测内核分别启动两张 ext2 测试盘。两轮均应报告 `643/643 passed, all OK`，并分别回收返回 42 和 73 的磁盘子程序。用户态测试覆盖引号与参数边界、8193 字节的十段管道、逐段重定向、末段退出状态、连续 32 条失败管道后的恢复，以及 `write_all` 的短写和中断重试。串口测试覆盖 `wc -l`、三段管道运行和启动期间的 Ctrl-C、提示符恢复、行编辑、Ctrl-D 和目录操作。命令返回 0 表示完整回归通过。

RISC-V 配置从 `arch/riscv/tests/` 选择 Sv39 测试和四个汇编探针。内核依次执行启动自测、rootfs 自测和开中断后的运行时自测，共 22 组。[v1.0 基线](docs/BASELINE-v1.0.md)

## 目录结构

```
arch/riscv/            架构相关代码
  head.S               内核入口：建立启动栈、清零 BSS
  kernel.ld            链接脚本
  sbi.c                SBI 调用封装
  include/asm/         架构相关头文件
include/minux/         内核通用头文件（types.h、string.h ...）
block/                 只读扇区接口和固定容量缓存
drivers/virtio/        virtio-mmio 传输与 virtio-blk 读请求
fs/                    VFS 路径与挂载、目录遍历、fd 表、可写 ramfs、只读 ext2、newc 归档、控制台和管道
init/                  通用初始化（start_kernel）
kernel/                核心子系统（printk、panic、调度、任务与进程组、信号）
lib/                   通用库函数（string、vsprintf）
mm/                    启动内存表、buddy、slab、虚拟地址空间管理
user/                  /init、hello、echo、cat、pwd、ls、sh、wc（启动归档）和 /disk/bin/child（ext2）
  libc/                用户态头文件、启动入口、系统调用封装、errno、堆分配器、信号与终端控制、环境与目录接口
tests/                 内核自测和 QEMU 串口集成测试
docs/                  文件系统、内存管理、调度、FDT、异常与中断设计文档及路线图
```

## 设计文档与路线图

- [文件系统](docs/FS.md)
- [内存管理](docs/MM.md)
- [内核线程与调度](docs/SCHED.md)
- [设备树与早期启动](docs/FDT.md)
- [异常、系统调用与中断](docs/TRAP.md)
- [v1.0 路线图](docs/ROADMAP.md) · [v2.0 开发路线图](docs/ROADMAP-v2.md)
