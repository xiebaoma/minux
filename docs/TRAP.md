# Trap、定时器与外部中断

## 启动与处理流程

`riscv_boot_kernel()` 首先调用 `trap_init()`，将 `stvec` 指向统一的汇编入口。RISC-V 发生 trap 时，硬件将返回地址、状态和原因写入 `sepc`、`sstatus`、`scause`、`stval` 等 CSR，然后跳转到该入口。汇编在任务的内核栈上建立 `pt_regs`，保存全部通用寄存器与这四个 CSR，再调用 C 处理函数。

未处理的内核异常和中断会打印 `scause` 编号、`sepc`、`stval` 与 `sstatus`，随后停机。定时器中断由 `scause=5` 分发，外部中断由 `scause=9` 分发。处理后从 `pt_regs` 恢复现场并执行 `sret`，回到原执行位置。处理器不会自动保存通用寄存器，这一步由汇编完成。

## 数据结构与取舍

`pt_regs.x[0..31]` 按寄存器编号存放，其中 `x[0]` 始终为零，`x[2]` 是进入 trap 前的栈指针。其后依次是 `epc`、`status`、`cause`、`tval`。固定偏移由汇编和 C 共用，C 侧用编译期断言检查布局。保存区为 288 字节，保持 16 字节栈对齐。

v0.6 第一步支持从 U 模式进入 trap。内核执行时 `sscratch` 为零，S 模式 trap 继续使用当前内核栈。返回 U 模式前，汇编把当前任务的内核栈位置写入 `sscratch`。下一次用户 trap 先交换 `sp` 和 `sscratch`，再把用户 `sp` 保存到 `pt_regs`，同时清零 `sscratch`。用户态的 `gp` 和 `tp` 与其他寄存器一同保存，内核的 `gp` 和 `tp` 从用户 trap 现场上方恢复。

用户任务首次运行时使用内核预建的 `pt_regs`，设置用户入口和栈指针，并通过同一条 `sret` 路径进入 U 模式。此时 `sstatus.SPP` 为零。时钟抢占后的返回也使用这条路径。

## x86-64 Ring 3 与异常返回

内核通过 `iretq` 从预建的寄存器现场进入 Ring 3。来自 Ring 3 的定时器、COM1 中断或 CPU 异常使用 `TSS.RSP0` 指向的任务内核栈。硬件保存 `RIP`、`CS`、`RFLAGS`、`RSP` 和 `SS`，入口汇编再保存通用寄存器、向量与错误码。时钟 IRQ 发出 EOI 后可以切换任务，从中断返回时恢复原任务的现场。 [Intel 64 位中断栈帧](https://cdrdv2-public.intel.com/874240/325462-090-sdm-vol-1-2abcd-3abcd-4.pdf#page=3355)

异常按保存的 `CS` 判断来源。用户访问尚未分配的匿名页或写入已标记 COW 的只读页时，内核用缺页错误码区分读、写、取指，并交给 `mm_handle_user_fault()`。补页或 COW 成功后保留 `RIP` 重试。非法用户访问记录异常现场并结束当前任务。内核异常保留串口诊断与停机路径。系统调用、定时器中断、COM1 中断和已修复的用户缺页返回 Ring 3 前调用 `signal_deliver_pending()`。当前任务保存整数寄存器，`CR0.TS` 将浮点或 SIMD 使用交给设备不可用异常。 [Ring 3 自测](BUILD.md#x86-64-ring-3-自测)

### x86-64 `syscall` 入口

`x86_syscall_init()` 检查 `CPUID.80000001H:EDX.SYSCALL`，按现有 GDT 布局配置 `IA32_STAR`、`IA32_LSTAR` 与 `IA32_FMASK`，并置位 `IA32_EFER.SCE`。进入 `x86_syscall_entry` 时硬件保持 `RSP` 指向用户栈，由 `IA32_FMASK` 关闭 `IF`、`TF`、`DF` 与 `NT` 等标志；入口汇编用单核暂存槽保存用户 `RSP`，切到 `TSS.RSP0` 指向的任务内核栈，将 `RCX`（返回 `RIP`）、`R11`（保存的 `RFLAGS`）和全部通用寄存器组织成统一的 `pt_regs` 再进入 C 分发，首版统一经 `iretq` 返回用户态。

系统调用遵循 Linux x86-64 ABI，`RAX` 传调用号，`RDI`、`RSI`、`RDX`、`R10`、`R8`、`R9` 依次传参，`RAX` 返回结果。除 `RCX`、`R11` 与 `RAX` 外其余通用寄存器保持不变。v4.6 接通下文 RV64 表所列的通用系统调用，并额外接通 `fork`（57）。具体编号见 [asm/unistd.h](../arch/x86_64/include/asm/unistd.h)。未知调用返回 `-ENOSYS`，分发前及用户异常、中断返回时检查 `RIP` 位于用户区间，`RSP` 为规范地址，防止无效返回现场被子进程继承或触发内核态异常。执行型匿名映射需要同时指定 `PROT_READ`。

x86-64 的 `stat` 使用 144 字节布局，`st_nlink` 和 `st_blksize` 为 64 位，`st_mode` 位于偏移 24。原始 `rt_sigaction` 的结构为 32 字节，包含 `sa_restorer`，目前支持默认和忽略两种信号处理方式，flags 为零，掩码为 8 字节。内核和 libc 通过编译期断言核对结构大小及字段偏移。

x86-64 用户态 libc 提供 `user/libc/arch/x86_64/crt0.S`，按 System V AMD64 ABI 保持 `call main` 前 16 字节栈对齐、设置 `environ` 并将 `main` 返回值交给 `exit`，刷新缓冲流后调用 `_exit`。`syscalls.S` 将 C 7 参数 `__syscall6` 转为 Linux x86-64 `syscall` 约定。用户 C 程序采用 `-mgeneral-regs-only` 整数寄存器编译，浮点（x87）与 SIMD（SSE）指令经 `CR0.TS` 作为设备不可用异常终止对应用户任务。

### x86-64 I/O APIC 与 COM1 收发

COM1 使用 PC 的 PIO 地址 `0x3f8` 和 ISA IRQ 4，以 115200 波特、8N1 初始化。内核从 ACPI MADT 读取 I/O APIC 寄存器地址、GSI 基址和 COM1 的中断源覆盖项，确定触发方式、极性与对应的重定向表项。先屏蔽固件留下的 I/O APIC 路由，完成 TTY、LAPIC 和 IDT 初始化后，将对应表项指向启动 CPU 的向量 `0x24`，再开启 UART 接收中断。

`x86_com1_interrupt()` 调用[共用 16550 驱动](../drivers/tty/uart16550.c)，循环读取 IIR，处理完挂起的收发事件后再向 LAPIC 写 EOI。RX 和接收超时中断将 FIFO 中的字节交给 `tty_receive_char()`。TTY 发送队列从空变为非空时打开 THRE 中断，发送 FIFO 空时一次装入最多 16 字节，未启用 FIFO 时只写一个字节。队列排空即关闭 THRE，始终保留 RX 中断。

x86-64 系统调用入口会清除 IF。队列满时，写者通过 `wait_event_interruptible()` 让出 CPU，使其他任务或 idle 能接收串口中断。Ctrl-C 可通过 RX 中断向正在等待发送的前台组发送 `SIGINT`。[COM1 回归](../tests/test_qemu_x86.py) 核对 `cat init` 的完整输出，并在连续发送时注入 Ctrl-C。

## 系统调用与用户异常

U 模式的 `ecall` 进入 RISC-V 系统调用分发。Linux RV64 ABI 使用 `a7` 传调用号、`a0` 到 `a5` 传参数、`a0` 接收结果。

| v4.0 支持范围（38 个） | 系统调用（RV64 编号） | 参数和行为 |
|---|---|---|
| 路径、目录与元数据 | `getcwd`（17）、`mkdirat`（34）、`unlinkat`（35）、`chdir`（49）、`fchdir`（50）、`openat`（56）、`getdents64`（61）、`newfstatat`（79）、`fstat`（80）、`renameat2`（276） | 相对路径按工作目录或目录 fd 解析；支持建删目录、重命名（含 `RENAME_NOREPLACE`）、`unlinkat(AT_REMOVEDIR)`、128B RV64 `stat`（覆盖文件、目录、TTY、管道和套接字）与目录分批枚举。[VFS 路径与目录](FS.md#vfs-路径工作目录与目录枚举) |
| 文件与管道 | `dup3`（24）、`fcntl`（25）、`close`（57）、`pipe2`（59）、`lseek`（62）、`read`（63）、`write`（64） | `dup3` 的 flags 需为 0。`fcntl` 支持 `F_GETFL` 和 `F_SETFL`。`pipe2` 支持 `O_NONBLOCK`，管道容量为 4096 字节。`lseek` 支持 `SEEK_SET`、`SEEK_CUR` 和 `SEEK_END`，对流设备返回 `-ESPIPE`。普通文件支持 `O_APPEND` 原子追加写。 [文件状态标志与非阻塞 I/O](FS.md#v32-文件状态标志与非阻塞-io) |
| 多路复用 | `ppoll`（73） | 支持管道与 TTY 就绪、挂断及错误事件，以及 UDP 和 ICMP 数据报套接字的 `POLLIN`。支持相对超时和临时信号掩码。原始调用在传入掩码时要求第五个参数为 8 字节。 [多路复用](FS.md#v32-多路复用) |
| IPv4 数据报 | `socket`（198）、`bind`（200）、`sendto`（206）、`recvfrom`（207） | `AF_INET`、`SOCK_DGRAM` 支持 `SOCK_NONBLOCK`，协议可用 `0`（UDP）、`IPPROTO_UDP` 或 `IPPROTO_ICMP`。每个套接字的接收队列最多容纳 16 个数据报，支持 `MSG_DONTWAIT` 和接收端的 `MSG_TRUNC`。最后一个 fd 引用关闭时释放绑定和待收数据报。 |
| 控制台 | `ioctl`（29） | 串口 TTY 支持 `TIOCGPGRP`、`TIOCSPGRP`、`TIOCGMODE`、`TIOCSMODE` 和 `TIOCGWINSZ`（固定 80×24）。[串口与前台进程组](FS.md#串口按行输入与前台进程组) |
| 进程 | `exit`（93）、`getpid`（172）、`clone`（220）、`execve`（221）、`wait4`（260） | `clone` 提供 `fork` 语义，flags 为 `SIGCHLD`，栈参数为 0。`execve` 加载静态 RV64 ELF。`wait4` 支持阻塞等待和 `WNOHANG`，`rusage` 需为 `NULL`。[退出与等待](SCHED.md#v06-退出与等待) · [ELF 与初始栈](MM.md#v06-静态-elf-与初始栈) |
| 时间 | `nanosleep`（101）、`clock_gettime`（113） | 支持相对时长的可中断睡眠和 `CLOCK_MONOTONIC`。 [单调时钟与定时等待](SCHED.md#v32-单调时钟与定时等待) |
| 信号与进程组 | `kill`（129）、`rt_sigaction`（134）、`rt_sigprocmask`（135）、`rt_sigpending`（136）、`setpgid`（154）、`getpgid`（155） | 信号处理方式支持 `SIG_DFL` 和 `SIG_IGN`，信号位图参数为 8 字节。[进程组与信号](SCHED.md#v14-进程组与信号) · [挂起信号查询](SCHED.md#v15-挂起信号查询) |
| 虚拟内存 | `munmap`（215）、`mmap`（222） | `mmap` 支持私有匿名映射，`munmap` 支持解除部分映射。[映射标志与 VMA 拆分](MM.md#v12-私有匿名映射与-vma-拆分) |

未知调用返回 `-ENOSYS`。分发前将 `sepc` 增加 4，使返回用户态后从下一条指令继续执行。`execve` 成功时用新程序的入口、栈指针和清零后的寄存器替换旧现场，并执行 `fence.i`。

IPv4 数据报使用 16 字节的 `sockaddr_in`，端口和地址采用网络字节序。UDP 支持通配绑定和 `49152–65535` 的临时端口，在 MTU 1500 下最大负载为 1472 字节，超出返回 `EMSGSIZE`。接收时短缓冲区会截断这一份数据报，传入 `MSG_TRUNC` 则返回原始长度。ICMP 套接字发送 Echo Request 并接收带头部的 Echo Reply，内核设置 Echo 标识符和校验和。 [网络收发与错误语义](NET.md#报文所有权阻塞点与失败语义)

取指、读和写缺页分别转成对应的内存访问权限。若内存管理成功补页或完成写时复制，保留 `sepc` 并重试原指令。其余同步用户异常会记录 PID、异常号和地址，将异常映射成退出状态中的信号编号，然后通过 `task_exit_current()` 切走。此外，每次从系统调用、定时器抢占或已完成认领的外部中断返回 U 模式前，`riscv_trap_handler()` 都会调用 `signal_deliver_pending()` 投递未屏蔽的待处理信号。父进程可用 `wait4` 读取该状态。[内存管理](MM.md) · [退出与等待](SCHED.md)

### libc 接口

Minux 的自带程序静态链接最小 libc。下表列出 v3.1 至 v3.5 扩展所用的主要接口。系统调用封装将负错误码转换为 `-1` 并设置 `errno`。完整声明见 libc 头文件。 [头文件目录](../user/libc/include)

| 用途 | 头文件 | 接口 |
|---|---|---|
| 文件、目录与缓冲 I/O | `<sys/stat.h>`、`<unistd.h>`、`<stdio.h>`、`<regex.h>` | `stat`、`fstat`、`fstatat`、`lseek`、`mkdir`、`mkdirat`、`unlink`、`unlinkat`、`rmdir`、`rename`、`renameat2`，以及 `FILE` 流、整数格式化与正则接口 |
| 时间与就绪等待 | `<time.h>`、`<fcntl.h>`、`<poll.h>` | `clock_gettime(CLOCK_MONOTONIC)`、`nanosleep`、`fcntl` 的 `F_GETFL`/`F_SETFL` 和 `ppoll`。可用 `O_NONBLOCK` 配置 fd，`ppoll` 接收相对超时与可选信号掩码 |
| IPv4 数据报 | `<sys/socket.h>`、`<netinet/in.h>`、`<arpa/inet.h>` | `socket`、`bind`、`sendto`、`recvfrom`、`sockaddr_in` 及 `htons`/`htonl`/`ntohs`/`ntohl`。用 `<unistd.h>` 的 `close` 释放 fd，可用 `ppoll` 等待 `POLLIN` |

`<arpa/inet.h>` 提供字节序转换，命令行的数字 IPv4 地址由 `ping` 和 `udpcat` 自行解析。套接字封装覆盖数据报接口，支持范围见网络设计文档。 [网络支持范围](NET.md#范围与分层结构) · [文件工具与 libc 实现](FS.md#shell-管道与用户工具)

## 调度 tick 与睡眠截止时间

启动代码从 DTB 的 `/cpus/timebase-frequency` 取得 `time` 计数器频率。rootfs 就绪后，`platform_init_irqs()` 配置 PLIC 和 UART，随后 `timer_init()` 记录单调时钟起点，按 `CONFIG_HZ`（默认 100 Hz）计算调度周期，并通过 SBI TIME 设置首次调度 tick。定时器初始化打开 `sie.STIE`，通用启动入口随后打开总中断 `sstatus.SIE`。

SBI TIME 接收绝对计数值。内核在下一个周期 tick 和最早的睡眠截止时间中取较早者，把纳秒截止时间向上取整为硬件计数单位。中断处理唤醒到期任务，再重新设置定时器并派发就绪线程。周期计数只在周期 tick 到期时增加。若中断处理延后，下一周期仍沿原来的时间基准计算，错过的周期合并为一次调度 tick。

串口自测镜像在 idle 循环中报告首个 `CONFIG_HZ` tick，并在 shell 退出且至少经过 `2 * CONFIG_HZ` tick 后记录最终计数并关机。被切出的线程重新运行时，从自己内核栈上的 trap 现场恢复。 [SBI TIME 规范](https://docs.riscv.org/reference/sbi/v3.0/ext-time.html) · [内核线程与调度](SCHED.md)

## PLIC 与 UART 收发

`virt_probe_devices()` 再次遍历 DTB，读取 `/soc` 下的 PLIC 和 `ns16550a` UART 地址、UART 中断号以及 PLIC 的 S 模式上下文。当前只支持 QEMU `virt` 的单 hart 配置：`/soc/ranges` 必须为空，PLIC 的 `interrupts-extended` 每项按一个 phandle cell 加一个中断 cell 解析。探测时还会确认 UART 的 `interrupt-parent` 指向该 PLIC。当前 QEMU 配置得到 PLIC `0x0c000000`、S 上下文 1、UART `0x10000000`、IRQ 10。

PLIC 为 UART IRQ 设置正优先级、打开 S 上下文的 enable 位，并把阈值设为 0。UART 保留 OpenSBI 配置的波特率，开启接收 FIFO 与接收数据中断；最后打开 `sie.SEIE`。UART 请求中断时，CPU 进入 `scause=9` 的 trap。处理代码从 PLIC 认领 IRQ，通过 MMIO 调用与 COM1 相同的 16550 收发逻辑，再向 PLIC 写回同一 IRQ 号表示完成。PLIC 寄存器布局和认领流程见 [PLIC 规范](https://docs.riscv.org/reference/hardware/plic/_attachments/riscv-plic.pdf)。

UART 中断启用后，回显与用户写共用发送队列。早期控制台用于启动输出和内核诊断，紧急日志可直接输出。[串口按行输入](FS.md#串口按行输入与前台进程组)

## 验证

- v0.2 的 QEMU 自测记录为 `143/143 passed, all OK`。
- 用未加入仓库的临时镜像执行非法指令，QEMU 输出 `unhandled exception: cause=2` 和故障地址，验证了 trap 入口及异常诊断路径。
- QEMU 自测镜像按照配置频率输出首批 tick（默认 `timer: 100 ticks`），串口脚本完成后检查最终计数至少达到 `2 * CONFIG_HZ` 并正常关机，验证了重复设置定时器和中断返回路径。
- `make test` 通过无本地回显的串口管道发送按键，在两次输入之间等待定时器报告。脚本分别核对即时回显、退格序列和用户态 `cat` 输出的修正行，再检查两种 Ctrl-D 行为以及定时器关机。
