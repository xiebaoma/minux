# Minux

Minux 是一个面向 RISC-V 64 的类 Unix 宏内核。它参照 Linux 的内核架构，使用 Linux RISC-V 系统调用 ABI 的一个子集运行自带的用户态程序。

## 构建依赖

| 组件 | 已验证版本 |
|---|---|
| RISC-V 交叉编译工具链（GCC + binutils） | GCC 16.2.0 / binutils 2.47 |
| QEMU（`qemu-system-riscv64`） | 11.1.3 |
| cpio | 支持 `-o -H newc`（macOS 系统自带） |
| e2fsprogs（宿主机制作和校验 ext2 镜像） | 1.47.4 |
| GNU Make | 3.81 及以上 |
| Python 3（生成磁盘镜像、运行集成测试） | 3.9 及以上 |

## 构建与运行

```bash
git clone --branch main https://github.com/xiebaoma/minux.git
cd minux
make run
```

`make run` 默认使用 `build/disk.ext2`。从 v2.3 起，符合可写条件的 ext2 镜像挂载到 `/disk` 后，可以在已有目录中创建、覆盖和截短普通文件。[可写镜像范围](docs/FS.md#v23-首批可写范围与验收)

在 Minux shell 中创建并读取 `/disk/note`。

```sh
echo minux > /disk/note
cat /disk/note
```

重启时使用同一张镜像即可再次读取写入的内容。用 `make run DISK=/path/to/data.ext2` 可以指定已有的数据盘镜像。

从 v2.4 起，可以用 `cksum` 查看文件或标准输入的 CRC 校验值和字节数。

```sh
cksum /disk/note
cat /disk/note | cksum
```

如果 `/disk/note` 由上面的 `echo minux` 命令写入，两条命令都输出 `681398194 6`。第一条还会在行尾输出文件名。

## 回归测试

`make test` 运行双盘内核自测、块层和串口回归，再用同一张临时镜像完成写入、关机、重启读回和宿主机 `e2fsck -fn` 验收。[v2.3 验收记录](docs/FS.md#v23-发布回归)

串口回归用宿主机的 `cksum` 核对 Minux 读取磁盘文件和管道时输出的校验值与字节数，并检查空文件和多个文件中有一个打不开的情况。[v2.4 验收记录](docs/FS.md#v24-发布回归)

测试按盘显示各套件通过数，失败时展开断言，串口超时时显示最后收到的输出。用 `make test V=1` 可查看完整构建和串口日志，`make test-ext2-persistence` 可单独运行重启验收。

## 当前限制

- 正式支持的平台为 QEMU `virt` 上的单 hart RV64。用户程序使用静态 ELF64 和 RV64 软浮点 ABI。内核实现 24 个 Linux RV64 系统调用，按 Minux 支持的参数和标志运行。[系统调用支持表](docs/TRAP.md#系统调用与用户异常) · [ELF 加载](docs/MM.md#v06-静态-elf-与初始栈)
- `mmap` 支持私有匿名映射。`/tmp` 使用易失的 ramfs。ext2 普通文件支持直接块和一级间接块，1 KiB 块的镜像单文件上限为 268 KiB。[内存管理](docs/MM.md#v12-私有匿名映射与-vma-拆分) · [文件系统](docs/FS.md#启动和挂载)
- shell 支持简单命令、前台管道及 `<`、`>`。变量展开、通配符、后台作业和追加重定向留待后续版本。[Shell 管道与用户工具](docs/FS.md#shell-管道与用户工具)
