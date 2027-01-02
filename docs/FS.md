# 文件系统

## 启动和挂载

两种架构都从内置 initramfs 启动。`kernel_init_rootfs()` 调用 `platform_probe_boot_disk()`，将探测结果保存在 `boot_disk`。随后 `rootfs_init()` 将 newc 归档展开为 ramfs，用 `vfs_mount_root()` 建立根挂载，注册 `/dev/console`，挂载 `/proc` 并发布根路径。RISC-V 的 `/init` 带着 `PATH=/bin` 启动 `/bin/sh`。[内核启动](../init/main.c) · [根文件系统初始化](../init/rootfs.c) · [用户态启动](../user/init.S)

RISC-V 执行 `make run` 默认挂载 `build/mxfs.img`（首次运行自动创建并格式化 64 MiB MXFS 镜像，后续重启与重编译自动复用）；也可通过 `make run DISK=路径` 接入指定镜像，或通过 `make run DISK=` 无盘启动。根路径发布后，`mxfs_probe()` 只读校验超级块和根 inode。正式内核再通过 `mxfs_mount()` 校验位图与根目录，成功后把可写实例挂到 `/disk`。无盘或挂载失败时继续启动，`/disk` 保留为易失的 ramfs 目录。内核启动不格式化磁盘。[MXFS 格式、使用与限制](MXFS.md)

| 路径 | 来源和用途 |
|---|---|
| `/init` | initramfs 中的 ELF，由内核启动 |
| `/bin` | initramfs 中的原生命令目录（`hello`、`echo`、`cat`、`pwd`、`ls`、`sh`、`wc`、`cksum`、`mkdir`、`rmdir`、`rm`、`cp`、`mv`、`head`、`tail`、`grep`、`tee`） |
| `/tmp` | 可写 ramfs，保存本次启动创建的文件 |
| `/dev/console` | 串口 TTY，连接初始进程的标准输入、输出和错误 |
| `/disk` | RISC-V 正式内核的 MXFS 挂载点。只有挂载成功后，目录下的写入才会持久化 |
| `/disk/bin/child` | RISC-V 自测专用，来自挂在 `/disk` 的第二个 ramfs 实例 |

## VFS 路径、工作目录与目录枚举

与 Linux 的 VFS 分层一致，Minux 将名字层次、挂载关系、文件身份和打开状态拆开保存：[VFS 接口](../include/minux/fs.h) · [VFS 实现](../fs/vfs.c)

- `struct inode` 描述文件本身（`ino`、`mode`、`nlink`、`open_refs`、大小及读写/查找/遍历/目录变更/延迟回收回调），由所属文件系统实例持有。当 `nlink == 0 && open_refs == 0` 时由 VFS 触发底层 `evict()` 释放数据页/磁盘块与节点内存。
- `struct dentry` 将名字绑定到 `inode` 并维护父子关系、引用计数 `refs` 与 `hashed` 状态，支持内联/堆上变长重命名；删除时摘除 `hashed` 状态，待最后一个工作目录或打开句柄引用归零后释放，其余缓存项随 `vfs_umount_tree()` 统一释放。
- `struct vfsmount` 表示一次挂载，记录该实例的根 `dentry`、父挂载、挂载点 `dentry` 及子挂载链表；`struct path { mnt, dentry }` 表示名字空间中的具体位置。
- `task_struct` 持有 `struct fs_struct { root, pwd }`。初始用户任务将两者都设为 `vfs_root`（`/`），`fork` 按值复制给子进程，`execve` 保持不变。

`chdir` 与按路径查询的 `newfstatat` 使用 `user_path_at()` 或 `vfs_path_at()` 取得路径引用，使用后调用 `vfs_path_put()`。它们与 `openat` 采用相同的路径起点规则。绝对路径从任务的 `root` 开始并忽略 `dirfd`。相对路径在 `AT_FDCWD` 时从 `pwd` 开始，否则从 `dirfd` 对应的已打开目录 `file->path` 开始（无效 `fd` 返回 `-EBADF`，非目录 `fd` 返回 `-ENOTDIR`）。`..` 不会越过任务的 `root`。`execve` 仅接受可读普通文件，目录或流设备返回 `-EACCES`。

系统调用继续沿用 Linux RV64 编号与负错误码约定：[fd 表与目录系统调用](../fs/fdtable.c)

- `chdir(pathname)`（49）/ `fchdir(fd)`（50）：将当前任务的 `pwd` 更新为目标目录；不存在返回 `-ENOENT`，非目录返回 `-ENOTDIR`，无效 `fd` 返回 `-EBADF`。
- `getcwd(buf, size)`（17）：经 `vfs_path_name()` 从 `pwd` 沿 `dentry` 与挂载链反向拼出相对 `root` 的绝对路径；当前工作目录已被删除（`!hashed`）或超出 `root` 范围返回 `-ENOENT`，缓冲区不足返回 `-ERANGE`，成功写回以 `NUL` 结尾的路径并返回包含 `NUL` 的字节长度。
- `openat(dirfd, pathname, flags, mode)`（56）为每进程提供 64 个 fd 槽，分配最低可用编号，表满时返回 `-EMFILE`。支持 `O_RDONLY`、`O_WRONLY`、`O_RDWR`、`O_CREAT`、`O_EXCL`、`O_APPEND`、`O_NONBLOCK`、可写打开时的 `O_TRUNC`，以及只读打开目录和 `O_DIRECTORY`（`0200000`）。可写、截断或带 `O_CREAT` 打开目录返回 `-EISDIR`，对非目录指定 `O_DIRECTORY` 返回 `-ENOTDIR`，`O_DIRECTORY | O_CREAT` 返回 `-EINVAL`。创建时接受 `mode` 参数，权限检查留待后续版本。
- `getdents64(fd, dirent, count)`（61）：要求 `fd` 为已打开目录（否则返回 `-EBADF` 或 `-ENOTDIR`）。`ramfs` 采用尾插子项并以单调递增序号为游标，先合成 `.` 与 `..` 再输出子项，枚举中途增删文件不会扰乱已遍历位置。`vfs_iterate()` 确保 `.`、`..` 和挂载点子项（如 `/` 下的 `proc`）均报告为 `DT_DIR`。内核按 8 字节对齐填充 `struct minux_dirent64`（与 Linux `linux_dirent64` 布局一致），清零对齐尾字节；连首条记录都放不下时返回 `-EINVAL` 且不推进游标，读至末尾返回 `0`。游标保存在 `file->pos`，`fork` 共享的目录 `fd` 共享游标。
- `lseek(fd, offset, whence)`（62）：支持 `SEEK_SET`、`SEEK_CUR`、`SEEK_END`，拒绝负偏移与 `off_t` 溢出；对匿名管道和 `/dev/console` 等流设备返回 `-ESPIPE`。带 `O_APPEND` 打开的普通文件每次写入在锁内原子定位到当前文件尾并推进偏移。
- `newfstatat(dirfd, pathname, statbuf, flags)`（79）/ `fstat(fd, statbuf)`（80）：输出 128 字节 Linux RV64 布局的 `struct minux_stat`（含 `st_dev`、`st_ino`、`st_mode`、`st_nlink`、`st_size`、`st_blksize`、`st_blocks`），覆盖普通文件、目录、字符设备（`/dev/console`）与匿名管道（`S_IFIFO`），支持 `AT_SYMLINK_NOFOLLOW` 与 `AT_EMPTY_PATH`。
- `mkdirat(dirfd, pathname, mode)`（34）、`unlinkat(dirfd, pathname, flags)`（35，含 `AT_REMOVEDIR`）与 `renameat2(olddirfd, oldpath, newdirfd, newpath, flags)`（276，含 `RENAME_NOREPLACE`）：统一在 VFS 层完成父目录解析、挂载点 `-EBUSY`、跨挂载 `-EXDEV`、`.`/`..` 拦截、目录移入自身子树 `-EINVAL`、目录/非目录覆盖规则与非空目录 `-ENOTEMPTY` 校验；删除仍有活跃打开句柄或工作目录引用的文件/目录时先摘除名字项，待最后一个引用关闭后经 `vfs_close()` / `path_put_locked()` 触发底层 `evict()` 回收。

普通文件的 `read` 和 `write` 按实际传输量推进偏移；对已打开目录调用 `read` 返回 `-EISDIR`。独立打开各有自己的位置，`fork` 继承的 `fd` 共享位置，`execve` 保留 `fd`，`close` 和进程退出释放引用。归档文件首次写入时复制到可写内存，重启后恢复归档内容。当前 `VFS_PATH_MAX`（128 字节，含结尾 `NUL`）同时约束传入路径和 `getcwd` 输出长度；`fs_lock` 为关本地中断自旋锁。

## 磁盘文件的锁与引用

MXFS 的查找、创建、枚举、读写、截断、删除与最终回收都可以睡眠。嵌套时按以下顺序取锁，未涉及的位置可以跳过。

1. `file->pos_lock` 保护一次普通文件读写、定位或目录枚举的共享偏移。所有 512 B 分块都在同一次加锁内，`fork` 和 `dup` 保留同一打开对象。管道和套接字沿用各自的流操作。
2. `mnt->op_lock` 指向 MXFS 已有的实例互斥锁。一次系统调用内，选择追加位置与写入全部分块共同持锁，独立打开的 `O_APPEND` 文件也不会在分块边界互相穿插。回调只调用已持锁的 MXFS 接口。
3. 短暂取得 `fs_lock` 检查或更新 dentry、挂载关系、路径引用和公开的 inode 大小。设备 I/O 在释放这把自旋锁后进行。运行期设备互斥锁只保护单个扇区或 Flush 请求，不嵌套获取 `fs_lock`。

进入可睡眠挂载时，VFS 在 `fs_lock` 内固定路径和挂载，放开自旋锁后等待实例锁。重新检查路径仍有效、挂载未冻结，再选择同名项。实例锁覆盖磁盘操作和内存发布。回调做 I/O 前释放 `fs_lock`。单核下交还实例锁到重新取得 `fs_lock` 之间保持关中断，调用者可安全取得返回对象的引用。`path_walk` 和 `vfs_lookup` 的结果是借用指针，跨临界区使用路径应配对调用 `vfs_walk_get` 与 `vfs_path_put`。

每个 MXFS 运行时 inode 对应唯一的 dentry。`open_refs` 包括路径和独立打开对象，`dup2` 和 `fork` 增加共享 file 的引用。子 dentry 直到销毁才归还父 dentry，即使父子都已摘除也能通过 `..` 逐级返回。在已删除的 cwd 上调用 `getcwd` 或创建对象会返回 `-ENOENT`。

最后一次归还路径时，VFS 在 `fs_lock` 内收集链接数、打开引用和 dentry 引用都归零的对象，包括连带释放的父目录。随后在自旋锁外持实例锁同步回收，全程保留挂载引用。退出任务在标为 `TASK_DEAD` 前交还文件和路径，避免 idle 执行磁盘回收。正常关机与重启先进入关机态拒绝新的外部文件系统操作、排空在途磁盘操作，再保持单核关中断遍历任务表完成最后的延迟回收，随后通过 `vfs_sync_all()` 在自旋锁外逐个调用挂载实例的同步回调（MXFS 执行最终设备 Flush 并核对 `failed` 状态；同步失败时打印错误告警并继续完成硬件关机或重启）。

普通文件的 `st_blocks` 按逻辑长度向上取整到 512 B 扇区，不能用来推算稀疏文件的实际占用。MXFS 仍不支持同盘改名或动态卸载。常规 RISC-V 自测使用第二个 ramfs，专用 MXFS 测试单独占用设备及挂载点。

[路径和挂载](../fs/vfs.c) · [文件描述符](../fs/fdtable.c) · [MXFS 回调](../fs/mxfs/vfs.c)

## 标准流、复制与管道

内核在首次调度 `/init` 之前打开 `/dev/console`，将 fd 0 设为只读，将 fd 1 和 fd 2 设为只写。RISC-V 自测启动日志中的 `minux: hello through pipe` 是子进程写入匿名管道、父进程从管道读回后通过 `write(1, …)` 输出的内容。

`dup3(oldfd, newfd, 0)` 将目标槽替换为源打开文件的引用，两个 fd 共享访问模式、状态标志和偏移。替换时释放目标槽的旧引用，因此覆盖管道的最后一个写端也会触发 EOF。Minux 当前支持 flags 为 0，源和目标必须不同。

`pipe2(fds, 0)` 返回读端和写端。每条管道有 4096 字节的环形缓冲区，读空、写满时通过可中断等待队列睡眠。最多 4096 字节的单次写入会等待足够空间；阻塞期间若收到未忽略信号，零进度读写返回 `-EINTR`，已写入部分字节的 `write` 先返回已写字节数，再在返回用户态前投递信号。最后一个写端关闭后，读端先读完剩余数据，再返回 0。最后一个读端关闭后，写入返回 `-EPIPE`。

### v3.2 文件状态标志与非阻塞 I/O

`fcntl(fd, F_GETFL)` 返回访问模式和文件状态标志。`F_SETFL` 可设置或清除 `O_APPEND` 与 `O_NONBLOCK`，访问模式保持打开时的值。经 `dup3` 和 `fork` 共享同一个打开文件的 fd 也共享这些标志。各次独立打开各有一份状态。

`pipe2(fds, O_NONBLOCK)` 同时为两端开启非阻塞模式。空管道有存活写端时读立即返回 `-EAGAIN`。不超过 4096 字节的写入需要一次容纳全部字节，空间不足时返回 `-EAGAIN`。更大的写入可以按剩余空间短写，空间为零时返回 `-EAGAIN`。EOF 与 `-EPIPE` 仍由对端关闭触发。

非阻塞 TTY 读在无可读取输入时返回 `-EAGAIN`。规范模式等换行或 Ctrl-D 提交输入，原始模式收到字节即可读取。非阻塞写在发送队列没有空间时返回 `-EAGAIN`，有空间时可以短写。

### v3.2 多路复用

libc 的 `<poll.h>` 提供 `ppoll(fds, nfds, timeout, sigmask)`。每次调用最多检查 64 项，返回 `revents` 非零的项数。负 fd 被跳过，无效的非负 fd 返回 `POLLNVAL`。错误与挂断状态可直接写入 `revents`，普通事件由 `events` 选择。零超时立即检查，正超时到期返回 0，`NULL` 超时表示无限等待。libc 传给原始系统调用的是超时副本。

管道读端有数据时报 `POLLIN`，最后一个写端关闭时报 `POLLHUP`，两种状态可以同时出现。写端有空间时报 `POLLOUT`，最后一个读端关闭时报 `POLLERR`。TTY 输入按 `read` 的就绪条件报告，规范模式下换行和 Ctrl-D 提交后可读，原始模式下收到字节即可读。TTY 只在发送队列还有用户可用空间时报告 `POLLOUT` 和 `POLLWRNORM`。普通文件的读写事件始终就绪。 [定时等待与信号掩码](SCHED.md#v32-单调时钟与定时等待)

## v3.2 只读 procfs

rootfs 初始化时将 procfs 挂到 `/proc`，目录模式为 `0555`，常规文件为 `0444`。可用 `ls /proc` 列出系统文件和当前 PID，或用 `cat` 读取以下文件。

| 文件 | 输出 |
|---|---|
| `/proc/meminfo` | `MemTotal` 和 `MemFree`，单位为 `kB`。总量取 buddy 接管的可分配页数，空闲量取当前空闲页数。 |
| `/proc/uptime` | 一列单调时间，单位为秒并保留两位小数，起点为平台定时器初始化。 |
| `/proc/<pid>/stat` | `pid (comm) state ppid pgrp`。PID `0` 为启动/空闲内核任务 `idle`，`task_create` / `task_create_named` 创建的内核线程同样分配递增正整数 PID，`ppid` 与 `pgrp` 均为 `0`；用户任务 `pgrp > 0`，`comm` 来自最近一次成功执行的文件名，`fork` 继承该名称。状态为 `R`（运行或就绪）、`S`（可中断睡眠）、`D`（不可中断等待）或 `Z`（僵尸）。 |
| `/proc/<pid>/maps` | 按地址升序每行输出一段用户 VMA：`start-end rwxp 00000000 00:00 0`。内核任务及已释放地址空间的僵尸进程输出为空。 |

每次打开常规文件会生成快照。分段读取、`lseek` 和 `fstat` 使用同一份内容，复制或继承的 fd 共享文件偏移。PID 仍在任务表中时，VFS 可以复用已缓存的目录项。任务回收后，procfs 从所有挂载实例摘除对应的 PID 子树，新查找返回 `ENOENT`，已打开的 `stat` 仍可继续读取原快照。

`free`、`uptime` 和 `ps` 安装在 `/bin`，可通过默认的 `PATH` 运行。 `free` 从 `meminfo` 读取总量和空闲量，以 `kB` 显示这两项及其差值。`uptime` 显示保留两位小数的运行秒数。`ps [-aeuk]` 按 PID 递增显示 `PID`、`PPID`、`PGID`、`STAT` 和 `COMMAND`：无参数或 `-u` 仅显示用户任务，`-k` 仅显示内核任务，`-a`、`-e` 或 `-uk` 同时显示用户任务和内核任务（内核任务的 `COMMAND` 以 `[comm]` 形式展示，如 `[idle]`）。枚举后退出或被回收的任务会被跳过，其余任务继续输出。

## Shell 管道与用户工具

shell 在启动进程前解析整行。单引号和双引号都保留其中的空格和操作符，空引号可传递空参数，相邻的引号内外片段可合成同一个参数。引号外的 `|`、`<`、`>` 和 `>>` 可以紧邻参数。当前语法范围为简单命令、前台管道以及标准输入、覆盖输出（`>`）和追加输出（`>>`）重定向。变量展开、通配符与后台作业留待后续版本。

shell 逐段创建数据管道。父进程在两次 `fork` 之间只保留下一段需要的读端。子进程先连接管道，再按书写顺序打开本段的重定向文件，因此本段显式指定的标准流可以替换管道端点。单独执行 `cd [dir]` 会改变 shell 的工作目录，管道中的 `cd` 只改变所在子进程的工作目录。无参数的 `cd` 使用 `/`，外部命令经 `execvp` 查找。

交互模式下，shell 在提示符处忽略 `SIGINT`。启动前台管道时，shell 屏蔽 `SIGINT`，各子进程等待一根同步管道的 EOF。父进程将所有子进程加入同一组，再用 `tcsetpgrp` 交出终端。如果建组期间按了 Ctrl-C，父进程通过 `sigpending` 查到挂起的 `SIGINT`，转发给整组后才关闭同步管道。各段结束后，shell 按 PID 回收全部子进程，收回终端并显示提示符。

脚本模式下，各段继承调用者的进程组。脚本在 EOF 返回最后一条有效命令的状态，空脚本返回 0。管道状态取自末段，末段被信号终止时返回 `128 + 信号号`。父进程建管或派生失败时，关闭剩余端点，终止并回收已经启动的子进程，该行返回 1。

libc 的 `write_all` 在短写后继续写出剩余字节，遇到 `EINTR` 时重试，完整写出时返回 0。`wc -l` 分块读取标准输入，统计换行符，并将十进制计数和换行写到标准输出。读写失败时返回 1。

v3.1 移除外部第三方工具目录，在 `user/` 下以原生 C 代码统一实现 `cksum` 及 8 个常用文件/文本工具（`mkdir`、`rm`、`cp`、`mv`、`head`、`tail`、`grep`、`tee`），与既有内建命令一同静态链接进正式和测试镜像。其中 `mv` 在遇到跨挂载点 `EXDEV` 时自动回退为完整递归复制后再删除源路径；`rm`/`cp`/`mv` 递归前先收集子项并关闭目录句柄，避免深层目录耗尽每进程 fd 槽位；`grep` 复用自研 POSIX `<regex.h>` 引擎支持 BRE、`-E`、`-F`、`-i`、`-v`、`-n`、`-c`、`-l`、`-q` 与多 `-e` 模式。

Minux libc 提供带缓冲的 `FILE` 标准流（`stdin`/`stdout`/`stderr`、`fopen`/`fdopen`/`freopen`/`fclose`、`fread`/`fwrite`、`fgetc`/`ungetc`/`fgets`/`getdelim`/`getline`、`fseek`/`ftell`/`rewind`、`setvbuf`），`stdout` 按 `isatty()` 自动切换行缓冲或块缓冲，`stderr` 保持无缓冲，进程从 `main()` 返回或调用 `exit()` 时自动执行 LIFO `atexit()` 并 `fflush(NULL)`。格式化引擎支持完整宽度/精度/长度修饰与整数/字符/字符串/十六进制/八进制/指针转换；同时提供 `strtol`/`strtoll`/`strtoul`、`<ctype.h>`、`<libgen.h>`、`<sys/queue.h>` 及无递归、抗指数回溯的 Pike VM POSIX `<regex.h>`。[libc 标准流实现](../user/libc/stdio.c) · [POSIX 正则实现](../user/libc/regex.c)

## 串口按行输入与前台进程组

[控制台设备](../fs/console.c) 将读写、`poll` 和 `ioctl` 接到 TTY。启动 `/init` 时内核把它的进程组设为前台组。`TIOCGPGRP`、`TIOCSPGRP` 支持查询与交接前台组。设置非正组号返回 `-EINVAL`，组不存在时返回 `-ESRCH`。`TIOCGWINSZ` 报告 80×24，未知命令返回 `-ENOTTY`。libc 据此实现 `tcgetpgrp`、`tcsetpgrp` 和 `isatty`。

[TTY 输入规程](../drivers/tty/tty.c) 在规范模式下即时回显，BS 和 DEL 删除行尾字符，回车或 LF 提交一行。512 字节的输入环为换行或 Ctrl-D 预留一个位置。`read` 每次最多取一行并保留换行符，读不完的部分留待下次读取。Ctrl-D 提交此前的字节，空行首的 Ctrl-D 使一次读取返回 0。Ctrl-C 清空输入、回显 `^C` 并向前台进程组发送 `SIGINT`。

`TIOCGMODE` 和 `TIOCSMODE` 查询与切换输入模式。两种原始模式都逐字节交付输入并关闭内核回显。`vim` 使用的 `MINUX_TTY_RAW` 保留 Ctrl-C 信号。[交互式 shell](../user/sh_edit.c) 仅在读命令时使用 `MINUX_TTY_RAW_NOISIG`，自行处理 Ctrl-C、方向键、UTF-8 行编辑、16 条历史和 Tab 补全。执行命令前 shell 恢复原模式，提前输入的字节仍可由前台作业读取。原始模式的持有者异常退出时，内核恢复规范模式。

[TTY 输出队列](../drivers/tty/output.c) 保存 2048 个原始字节，其中 128 个位置预留给回显、终端恢复和日志。用户写满队列后进入可中断等待，发送中断腾出空间时唤醒写者和 `ppoll`。若遇到信号或用户内存错误，已经写入的字节数优先返回，零进度才返回 `-EINTR` 或 `-EFAULT`。出队时将 LF 扩展成 CRLF，其余字节原样发送。中断回显不睡眠，预留空间也耗尽时会跳过回显，仍处理输入和信号。

## 块设备与自测

通用层提供直接读 `blk_read`、缓存读 `blk_read_cached` 和扇区写 `blk_write`，参数为起始扇区、扇区数和内核缓冲区。每台设备有一把互斥锁与 8 个直接映射的扇区读缓存槽。单核启动和自测的 idle 上下文不等待互斥锁，在关本地中断后检查设备是否独占可用，忙时返回 `-EBUSY`。整个范围在发出 I/O 前检查，对只读设备或未提供写回调的设备调用 `blk_write` 返回 `-EROFS`。零长度读写可从盘尾开始，后端在多扇区传输中途出错时，前面的扇区可能已完成。写入命中缓存槽时，先将槽位标为失效再调用后端写回调；成功则同步更新槽内数据并恢复有效，失败则保持失效以迫使后续缓存读重新向后端取数，未命中的同槽其他扇区不会被驱逐。[块设备实现](../block/block.c)

`blk_write()` 等待写请求完成。文件系统可在一批写入成功后调用 `blk_flush(dev)`，等待设备确认此前已完成的写入持久化。缺少刷新回调时返回 `-ENOTSUP`，后端错误原样传给调用者。

RISC-V 平台从设备树收集启用的 virtio-mmio 窗口，启动时选取第一块现代 MMIO v2 块设备作为启动盘。驱动协商 `VIRTIO_BLK_F_RO` 以识别只读设备，并在协商 `VIRTIO_BLK_F_FLUSH` 后支持显式刷新。队列 0 串行处理读、写和刷新请求。写和刷新请求校验设备仅写回 1 字节状态字；后端返回 I/O 错误状态时向上层报告 `-EIO` 且队列继续可用，超时或违反协议长度时停用该队列并保留静态 DMA 缓冲区。[virtio-blk 驱动](../drivers/virtio/blk.c)

`make test` 会分别报告 `block (memory)` 和 `block (virtio-mmio)`。测试为 QEMU 准备包含 32 个已知扇区的原始镜像副本，与内存模拟盘共用容量、读写、缓存一致性、相邻扇区边界和越界检查。内存模拟盘统计后端读写次数并注入错误，QEMU 测试环境同时额外挂接只读盘与 `blkdebug` 故障盘，覆盖写入失败、刷新失败和队列恢复。宿主机核对整盘后，第二个 QEMU 进程重新打开同一镜像，由内核直接读回写入扇区和相邻扇区。[块设备自测](../tests/test_block.c)

文件系统只向 `struct block_device` 请求扇区。QEMU 平台发现、MMIO 地址映射和 DMA 地址转换留在平台层，virtio 请求队列由驱动管理。移植到其他架构时，新块设备后端实现相同的扇区接口即可复用上层文件系统逻辑。[块设备接口](../include/minux/block.h) · [RISC-V 平台探测](../arch/riscv/virt.c)

RISC-V 自测将子程序、二进制样本和目录枚举样本打包为 `testfs.cpio`，通过第二个 ramfs 实例挂到 `/disk`。这样可以验证跨挂载点路径解析、`EXDEV` 和程序加载；用户态 `/test/dirs` 与串口回归进一步覆盖单条目 `getdents64` 分批读取、`opendir`/`readdir` 缓冲区重填、`fork` 工作目录隔离与共享目录游标，以及 `cd`、`pwd`、`ls`、跨 `/disk` 挂载点的 `cd ..`、管道、重定向与 `cksum` 校验。[样本生成脚本](../tests/mktestfs.py) · [挂载和路径测试](../tests/test_rootfs.c) · [目录用户态测试](../tests/user/dirs.c) · [串口回归脚本](../tests/test_uart_irq.py)
