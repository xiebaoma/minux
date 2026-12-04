# Minux v3.0 发布基线

2026-12-04 从干净源码构建并验证了 Minux v3.0。宿主机为 macOS arm64，使用 GCC 16.2.0、binutils 2.47、QEMU 11.1.3、e2fsprogs 1.47.4、GNU Make 3.81 和 Python 3.9.6。虚拟机使用 OpenSBI 1.8.1 和 QEMU RISC-V `virt`，配置为单 hart、128 MiB RAM。

## 全量回归

`make test` 返回 0。三项构建检查覆盖默认架构、正式与自测镜像的构建隔离，以及未知架构报错。双盘回归每次启动前都将模板镜像复制为工作副本，不修改 `build/disk.ext2` 与测试模板盘；随后在独立临时目录中执行同镜像重启验收。

| 测试盘模板 | 内核检查 | `/init` 回收的磁盘子程序状态 | 串口集成与 `cksum` | 宿主机扇区回归 |
|---|---:|---:|---|---|
| `build/test/disk.ext2` | 28 组，993/993 通过 | 42 | 通过 | 通过 |
| `build/test/disk-alt.ext2` | 28 组，993/993 通过 | 73 | 通过 | 通过 |

两轮均验证了内核和固件内存保留、匿名映射与堆回收、进程组和信号、块设备扇区写入与读缓存一致性、只读盘及 `blkdebug` 写故障恢复、ext2 分配与写故障回滚、多级管道与 Ctrl-C 恢复，并用宿主机 `cksum` 核对磁盘文件和管道输入（`225307667 17445`）、空文件（`4294967295 0`）以及缺失文件错误退出。同镜像重启验收在临时副本上跨直接块与一级间接块边界完成创建、覆盖（`12,325 B`）和截短重写（`6 B`），写入轮 `5/5`、只读重启读回轮 `3/3` 全部通过，宿主机 `e2fsck -fn` 返回 0。[构建测试](../tests/test_build_arch.py) · [内核自测入口](../tests/runner.c) · [串口测试](../tests/test_uart_irq.py) · [持久化验收](../tools/test_ext2_persistence.py)

## 正式镜像验收

`make run` 构建并挂载默认数据盘 `build/disk.ext2`，从 `/init` 启动并在回收退出状态为 42 的 `/disk/bin/child` 后进入 `minux$`。在 shell 中执行 `echo minux > /disk/note`，运行 `cksum /disk/note` 输出 `681398194 6 /disk/note`，`cat /disk/note | cksum` 输出 `681398194 6`。按 Ctrl-A 再按 `x` 正常退出 QEMU 后再次执行 `make run`，构建直接复用同一张 `build/disk.ext2`；重新进入 `minux$` 后，`cat /disk/note` 输出 `minux`，再次运行 `cksum /disk/note` 仍输出 `681398194 6 /disk/note`。退出 QEMU 后，宿主机执行 `e2fsck -fn build/disk.ext2` 返回 0。

## 复现

安装 [构建依赖](../README.md#构建依赖) 后，在宿主机执行：

```sh
git clone --branch v3.0 https://github.com/xiebaoma/minux.git
cd minux
make test
make run
```

核对 `make test` 中两张测试盘的 28 个自测套件、串口集成、宿主机扇区回归，以及末尾 `ext2 persistence` 的写入、重启读回和 `e2fsck -fn` 全部为 `OK`。进入正式镜像的 `minux$` 后执行：

```sh
echo minux > /disk/note
cksum /disk/note
```

确认输出为 `681398194 6 /disk/note`，按 Ctrl-A 再按 `x` 退出 QEMU。再次运行 `make run`，进入 `minux$` 后执行：

```sh
cat /disk/note
cksum /disk/note
```

确认分别输出 `minux` 和 `681398194 6 /disk/note`，再按 Ctrl-A、`x` 退出 QEMU。
