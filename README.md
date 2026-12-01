# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

**Minux v2.0** 支持通过 OpenSBI 在 QEMU `virt` 上以单 hart 启动。相较于 v1.0，v2.0 将架构相关构建和启动代码集中到 RISC-V 平台层，加入私有匿名 `mmap`/`munmap`、用户态堆、工作目录和目录遍历、进程组及可中断等待。shell 支持按 `PATH` 查找命令、单引号和双引号、多级前台管道、逐段重定向，并能用 Ctrl-C 中断整条前台管道。[Minux v2.0 发布页](https://github.com/xiebaoma/minux/releases/tag/v2.0)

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
git clone --branch v2.0 https://github.com/xiebaoma/minux.git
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

`make test` 先运行三项构建检查，再用同一个自测内核分别启动两张 ext2 测试盘。v2.0 两轮均通过 22 组、643 项内核检查和完整的串口集成测试，磁盘子程序分别返回 42 和 73。用户态测试覆盖匿名映射和堆、目录接口、信号、参数边界、8193 字节的十段管道、逐段重定向、末段退出状态、连续 32 条失败管道后的恢复，以及 `write_all` 的短写和中断重试。串口测试覆盖 `wc -l`、三段管道运行和启动期间的 Ctrl-C、提示符恢复、行编辑、Ctrl-D 和目录操作。命令返回 0 表示完整回归通过。

正式镜像的启动与交互验证步骤、工具链版本和双盘结果记录在回归基线中。[v2.0 发布基线](docs/BASELINE-v2.0.md) · [v1.0 回归基线](docs/BASELINE-v1.0.md)

## 当前限制

- 正式支持的平台为 QEMU `virt` 上的单 hart RV64。用户程序使用静态 ELF64 和 RV64 软浮点 ABI。内核实现 24 个 Linux RV64 系统调用，按 Minux 支持的参数和标志运行。[系统调用支持表](docs/TRAP.md#系统调用与用户异常) · [ELF 加载](docs/MM.md#v06-静态-elf-与初始栈)
- `mmap` 支持私有匿名映射。`/tmp` 使用易失的 ramfs，`/disk` 以只读方式挂载 ext2。[内存管理](docs/MM.md#v12-私有匿名映射与-vma-拆分) · [文件系统](docs/FS.md#启动和挂载)
- shell 支持简单命令、前台管道及 `<`、`>`。变量展开、通配符、后台作业和追加重定向留待后续版本。[Shell 管道与用户工具](docs/FS.md#shell-管道与用户工具)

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
