# Minux v2.0 发布基线

2026-12-01 从干净源码构建并验证了 Minux v2.0。宿主机为 macOS arm64，使用 GCC 16.2.0、binutils 2.47、QEMU 11.1.3、e2fsprogs 1.47.4、GNU Make 3.81 和 Python 3.9.6。虚拟机使用 OpenSBI 和 QEMU RISC-V `virt`，配置为单 hart、128 MiB RAM。

## 全量回归

`make test` 返回 0。三项构建检查覆盖默认架构、正式与自测镜像的构建隔离，以及未知架构报错。两次 QEMU 启动共用一个自测内核，分别挂载下表中的磁盘。

| 镜像 | 内核检查 | `/init` 回收的磁盘子程序状态 | 串口集成 |
|---|---:|---:|---|
| `build/test/disk.ext2` | 22 组，643/643 通过 | 42 | 通过 |
| `build/test/disk-alt.ext2` | 22 组，643/643 通过 | 73 | 通过 |

两轮均验证了内核和固件内存保留、匿名映射与堆回收、进程和信号、ramfs 与 ext2、libc 命令、长管道和失败恢复。串口脚本还检查了目录操作、行编辑、Ctrl-D、运行中及启动期间的 Ctrl-C，以及交互结束后定时器继续运行和 QEMU 正常退出。[构建测试](../tests/test_build_arch.py) · [内核自测入口](../tests/runner.c) · [串口测试](../tests/test_uart_irq.py)

## 正式镜像验收

`make run` 从 `/init` 启动，在回收退出状态为 42 的 `/disk/bin/child` 后进入 `minux$`。从 `/disk/bin` 执行 `pwd`、`ls`、`./child` 分别得到 `/disk/bin`、`child` 和退出状态 42。三段管道将计数重定向到 `/tmp/count`，随后读回 `1`。另一条三段前台管道成功传递一行输入，收到 Ctrl-C 后三个进程均因 SIGINT 退出，shell 恢复提示符并执行下一条命令。

## 复现

安装 [构建依赖](../README.md#构建依赖) 后，在宿主机执行：

```sh
git clone --branch v2.0 https://github.com/xiebaoma/minux.git
cd minux
make test
make run
```

核对 `make test` 的两轮输出都有 `643/643 passed, all OK`，磁盘子程序的回收状态依次为 42、73。进入正式镜像的 `minux$` 后，逐行执行：

```text
cd /disk/bin
pwd
ls
./child
cd /tmp
echo "hello Minux" | cat | wc -l > count
cat < count
cat | cat | cat
```

最后一条管道启动后输入一行文本并回车，核对该行经过管道输出。按 Ctrl-C，确认三个 `cat` 均因信号 2 退出，随后用 `echo recovered` 验证 shell 已恢复。按 Ctrl-A 再按 `x` 退出 QEMU。
