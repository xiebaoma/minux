# 网络子系统与收发路径

本文档说明 Minux 当前 IPv4/UDP 与 ICMP 网络子系统的数据结构、端到端收发路径、报文所有权、阻塞与失败语义、与 Linux 实现的对照，以及使用 QEMU `eth0` `pcap` 抓包从冷启动复现和诊断网络交互的方法。

## 范围与分层结构

Minux 在 RISC-V QEMU 和 x86-64 实机上共用 IPv4 单播协议栈。下文以 RISC-V 的 `virtio-net` 为例说明报文路径。[v4.0 QEMU 验收](https://github.com/xiebaoma/minux/blob/v4.0/docs/BASELINE-v4.0.md) · [v5.0 双架构验收](BASELINE-v5.0.md)

| 接口 | IPv4 地址 | 掩码 / 网关 | 链路层 | MTU |
|---|---|---|---|---|
| `lo` | `127.0.0.1` | 投递到本机地址（`127.0.0.1` 和已配置的 `eth0` 地址） | 无以太网头，直接投递到全局接收队列 | 1500 |
| `eth0` | RISC-V/QEMU 默认 `10.0.2.15/24` | 默认网关 `10.0.2.2`，启动时可覆盖 | 以太网（14 字节头）+ 现代 `virtio-mmio` 网卡驱动 | 1500 |
| `eth0` | x86-64 实机由 `minux.ip` 指定 | 前缀长度必填，网关可选 | Intel I226-V，轮询收发 | 1500 |

数据报接口支持 UDP 和 ICMP Echo。UDP 单包负载上限为 1472 字节，接收队列上限为 16 个数据报。IPv4 处理无选项、未分片的单播报文。TCP、IPv6、DNS、DHCP、广播、多播、IP 分片与转发均超出当前支持范围。RISC-V QEMU 的宿主机入站 UDP 转发绑定 `127.0.0.1`。x86-64 实机通过直连以太网验证双向通信。 [系统调用与 libc 接口](TRAP.md#系统调用与用户异常) · [路线图](ROADMAP.md#40-网络范围与后续计划)

网络分层与源码对应关系：

| 层级 | 源码文件 | 主要职责 |
|---|---|---|
| 系统调用与套接字层 | `net/socket.c`、`net/socket.h` | `socket`/`bind`/`sendto`/`recvfrom`，通过 VFS `stream_operations` 接入 fd 表、`read`/`write`/`close`/`fstat` 和 `ppoll` |
| 传输与控制协议 | `net/udp.c`、`net/icmp.c` | UDP 校验和与 64 桶端口表；ICMP Echo 套接字、内核 `icmp_echo()` 探测与自动回复 Echo Request |
| 网络层 | `net/ipv4.c`、`include/minux/ipv4.h` | 启动配置、`ipv4_route_lookup()` 选择出接口、源地址和下一跳、IPv4 头部封装与校验 |
| 邻居解析与以太网 | `net/arp.c`、`net/ethernet.c` | 8 槽 ARP 缓存、每目标 4 包等待队列、定时超时与重解析；以太网帧封装与按 EtherType 分发 |
| 设备抽象与收包线程 | `net/skbuff.c`、`net/device.c`、`net/loopback.c`、`net/input.c` | `sk_buff` 缓冲区管理、`net_device` 注册与全局 RX 队列（上限 64）、内核收包线程 `net_worker` |
| 网卡驱动与平台中断 | `drivers/virtio/net.c`、`drivers/virtio/mmio.c`、`arch/riscv/virt.c` | 现代 `virtio-net` 双队列（RX/TX 各 16 槽）、PLIC 中断注册与分发 |

RISC-V QEMU 的网络启动顺序见 [init/main.c](../init/main.c)。

1. `net_init()` 在 buddy/slab 与任务系统就绪后初始化网络子系统并注册 `lo`。
2. `platform_init_irqs()` 扫描 DTB 探测 `virtio-net` 设备，完成特性协商（`VIRTIO_NET_F_MAC`）、读取设备 MAC、投递 16 个 RX 缓冲区、注册 `eth0`，并向 PLIC 打开该设备中断；若启动未启用网络设备，则不存在 `eth0`，仅 `lo` 可用。
3. `net_start()` 选定 `lo` 和 `eth0`，从启动命令行读取 IPv4 配置，再创建内核收包线程 `net_worker`。

### x86-64 实机网口

[igc 网络适配层](../drivers/net/igc_net.c) 在控制器初始化成功后用网卡 MAC 注册 `eth0`。启动时网线可以处于断开状态。`net_start()` 在应用静态 IPv4 配置后启动驱动轮询线程和协议栈收包线程。裸帧自测镜像独占硬件队列。

- 发送时，`igc_tx_submit()` 将帧复制到 DMA 缓冲区。`xmit` 在每条返回路径上释放原包。队列满返回 `-EAGAIN`，断链返回 `-ENETDOWN`。
- 驱动线程每轮回收 TX 并分批收取 RX。空轮询时保留一个空的 `sk_buff`。收到完整帧后交给 `netif_rx()`，队列满时由它释放。空闲时线程定时休眠，断链后继续检查链路。详见 [硬件与 DMA](HWINFO.md) 和 [实机验收步骤](BUILD.md#x86-64-实机-ipv4icmpudp-验收)。

### 静态 IPv4 配置

启动参数采用 `minux.ip=地址/前缀[,网关]`。例如，直连网段用 `minux.ip=192.168.77.2/24`，需要默认路由时可指定 `minux.ip=192.168.77.2/24,192.168.77.1`。省略网关时，跨网段发送直接返回 `ENETUNREACH`，同网段流量继续通过 ARP 解析对端。

前缀长度为 0 至 32，地址和网关须为有效的 IPv4 单播主机地址。网关须与本机地址同网段且不同。显式配置有误时，内核打印警告，`eth0` 保持无 IPv4 地址，`lo` 仍可用。

x86-64 从启动卷的 [EFI/BOOT/MINUX.CFG](BUILD.md#在工控机上通过-u-盘启动) 读取启动参数。内核将配置应用到已注册的 `eth0` 后，在串口打印地址、掩码和网关。仅有 `lo` 时，串口会提示跳过有效的 `minux.ip`，回环仍可用。

在 macOS 或 Linux 上可通过 `BOOTARGS` 传给 RISC-V QEMU。例如，在 QEMU 默认网段内去掉客体的默认路由：

```sh
make run NET=1 BOOTARGS='minux.ip=10.0.2.15/24'
```

改用其他网段时，QEMU 网络后端或直连对端也需使用对应网段。`UDP_PORT` 快捷转发以默认客体地址 `10.0.2.15` 为目标。

## 核心数据结构

### `sk_buff`

`struct sk_buff`（[include/minux/skbuff.h](../include/minux/skbuff.h)、[net/skbuff.c](../net/skbuff.c)）采用单次 `kmalloc(sizeof(*skb) + capacity)` 的弹性数组布局，维护不变式 `head <= data <= tail <= end`，有效数据位于 `[data, tail)`：

```text
+------------+------------------+------------------+------------------+
| struct hdr |    headroom      |   [data, tail)   |    tailroom      |
+------------+------------------+------------------+------------------+
             ^                  ^                  ^                  ^
            head               data               tail               end
```

- 发送前由 `ipv4_alloc(payload_len)` 一次性分配 `capacity = 14 + 20 + payload_len`、`headroom = 34` 字节的 `sk_buff`。上层先用 `skb_put()` 追加协议载荷，随后 `ipv4_output()` 用 `skb_push(skb, 20)` 压入 IPv4 头，`ethernet_output()` 再用 `skb_push(skb, 14)` 压入以太网头，全程零拷贝重排。
- 接收时 `virtio-net` 中断按帧长度分配 `headroom = 0` 的 `sk_buff`，各层依次用 `skb_pull()` 剥离以太网头（14B）、IPv4 头（20B）和 UDP 头（8B），并在 IPv4 层用 `skb_trim()` 裁掉以太网最小帧长（60B）带来的尾部填充字节。
- `skb_put()` / `skb_push()` / `skb_pull()` / `skb_trim()` 在越界时均返回失败且保持原指针和数据不变。

### 设备、全局 RX 队列与 `net_worker`

- `net/device.c` 用自旋锁 `net_lock`（关本地中断）保护全局设备链表 `devices` 和全局接收队列 `rx_queue`（上限 `NET_RX_QUEUE_LIMIT = 64`）。
- `netif_rx(dev, skb)` 可在中断上下文（`virtio-net` RX）或普通内核上下文（`lo` 的 `loopback_xmit`）调用：入队后调用 `net_rx_wake()` 置位 `work_pending` 并唤醒等待队列 `net_wait`。
- `net_worker`（[net/input.c](../net/input.c)）在关本地中断区间内执行 `wait_event_interruptible_until(&net_wait, work_ready, NULL, arp_next_deadline())`：既能被新到报文或新发起的 ARP 解析唤醒，也会在最早的 `ARP_PENDING` 槽位到期时由定时器唤醒。每轮先执行 `arp_expire()`，再最多出队处理 64 个 `sk_buff`，按入接口类型分发给 `ipv4_input()`（回环）或 `ethernet_input()`（以太网）。

### `virtio-net` 双队列与 PLIC 中断

- `drivers/virtio/net.c` 静态持有 `struct virtio_net nic`，包含 RX（queue 0）和 TX（queue 1）两条大小为 16 的分离队列，以及对应的静态缓冲区 `rx_buffers[16]`、`tx_buffers[16]`。每个槽位为 `12B virtio_net_hdr + 1514B frame`，即使设备进入 `FAILED` 也不会释放仍在途的 DMA 地址。
- 发送由 16 位位图 `tx_free` 跟踪空闲槽。`virtio_net_xmit()` 在关本地中断区间内找到空闲槽、拷贝以太网帧（小于 60B 时补零到 `ETH_MIN_FRAME_LEN`）、更新描述符长度并提交到 `tx` avail ring、写 `QUEUE_NOTIFY`，随后无条件 `kfree_skb(skb)`。
- 硬件中断经 PLIC 进入 `virtio_net_handle_interrupt()`：先读并写回 `INTERRUPT_STATUS` / `INTERRUPT_ACK` 确认中断（避免丢失后续完成项），再依次执行 `reclaim_tx()` 回收已发送的 `tx_free` 槽位、执行 `drain_rx()` 读空 `rx` used ring；每帧拷贝到新分配的 `sk_buff` 后经 `netif_rx()` 交给 `net_worker`，最后将本轮已处理的 RX 描述符一次性重新投递并通知设备。

### ARP 缓存与状态机

`net/arp.c` 维护 8 槽静态缓存 `cache[8]`，按出接口和下一跳地址查找条目。在单 hart 下以关本地中断保护状态变更，并用 `waiters` 计数在阻塞期间固定槽位不被淘汰或覆写。条目有四种状态。

| 状态 | 含义 | 超时与迁出条件 |
|---|---|---|
| `ARP_EMPTY` | 未使用槽位 | 首次发送或收到指向本机的 ARP Request 时分配 |
| `ARP_PENDING` | 正在解析下一跳 MAC，已发广播 ARP Request | 最多缓存 4 个待发 `sk_buff`（`ARP_QUEUE_LIMIT = 4`），`expires = now + 1s`。收到合法 ARP Reply/Request 后转 `ARP_REACHABLE`；1 秒到期转 `ARP_FAILED` |
| `ARP_REACHABLE` | MAC 有效 | `expires = now + 60s`（`ARP_TTL_NS`）。命中且未过期时直接拷贝 MAC 调 `ethernet_output()`；超过 60 秒后再次发送会重新进入 `ARP_PENDING` |
| `ARP_FAILED` | 上次解析超时或发送失败 | `expires = 0`，`packets` 已排空。等待者全部退出（`waiters == 0`）后，再次发送到同一目标会复用该槽位重新进入 `ARP_PENDING` 并发送新的 ARP Request |

### 数据报套接字与 VFS 集成

- `sys_socket(AF_INET, SOCK_DGRAM [| SOCK_NONBLOCK], protocol)`（`protocol` 为 `0`、`IPPROTO_UDP` 或 `IPPROTO_ICMP`）分配 `struct inet_dgram` 和 `struct file`，将 `file->stream` 指向 `dgram_file_ops` 并安装到进程 fd 表。
- UDP 与 ICMP 各自维护 64 桶开放链表（`bindings[64]`、`ping_sockets[64]`），按端口或 Echo 标识符散列。UDP 隐式绑定从 `49152–65535` 轮询分配临时端口；ICMP 隐式绑定从 `1–65535` 分配不与活跃套接字及内核 `echo_waiters` 冲突的标识符。
- 每个套接字拥有独立的接收链表 `rx`（上限 `DGRAM_RX_LIMIT = 16`）和等待队列 `readable`。`inet_dgram_enqueue()` 分配 `struct inet_datagram` 包装 `(skb, peer)` 入队并调用 `wake_up_all(&sock->readable)`，同时唤醒阻塞在 `recvfrom()`、`read()` 或 `ppoll()` 上的任务。

## 端到端路径一：冷启动网关 `ping`

以冷启动后在 shell 中执行 `ping -c 1 10.0.2.2`（[user/ping.c](../user/ping.c)）为例，此时 ARP 缓存为空，一次往返经历“请求入队 → ARP 解析 → 发出 ICMP → 收到应答”四段：

```text
user/ping.c                 net/socket.c & icmp.c        net/ipv4.c & arp.c            drivers/virtio/net.c / QEMU
-----------                 ---------------------        ------------------            ---------------------------
socket(SOCK_NONBLOCK,ICMP)
sendto(16B Echo Req) -----> sys_sendto()
                              ipv4_alloc(16)
                              copy_from_user()
                              ping_send()
                                懒绑定 ICMP id
                                写 id 和校验和
                                ipv4_output(deadline=0) -> 选源 10.0.2.15，填 20B IP 头
                                                           同网段下一跳 = 10.0.2.2
                                                           arp_output(peer=10.0.2.2, 0)
                                                             缓存未命中 -> ARP_PENDING(1s)
                                                             ICMP skb 挂入 entry->packets
                                                             send_arp(REQUEST 10.0.2.2) -> ethernet_output(broadcast)
                                                                                           virtio_net_xmit() -> 拷贝并 kfree_skb
                                                             net_rx_wake()
  <-- 返回 16 (不阻塞等 ARP)
ppoll(POLLIN, 1s) --------> 挂入 sock->readable 阻塞

                                                           [QEMU 返回 ARP Reply]
                                                         <- net_worker <- netif_rx() <---- PLIC IRQ -> drain_rx()
                                                           ethernet_input() -> arp_input()
                                                             learn() -> complete():
                                                               状态转 ARP_REACHABLE(60s)
                                                               取出待发 ICMP skb --------> ethernet_output(gw_mac)
                                                                                           virtio_net_xmit() -> 拷贝并 kfree_skb

                                                           [QEMU 网关返回 ICMP Echo Reply]
                                                         <- net_worker <- netif_rx() <---- PLIC IRQ -> drain_rx()
                                                           ethernet_input() -> ipv4_input()
                                                             校验和、去填充、剥 20B 头
                            icmp_input() <---------------- 分发 IPPROTO_ICMP
                              按 id 查 ping_sockets
                              inet_dgram_enqueue()
                                入 sock->rx，wake_up_all(&sock->readable)
  <-- ppoll 返回 POLLIN
recvfrom(MSG_DONTWAIT) ---> dgram_receive()
                              出队、copy_to_user_exact()
                              free_datagram() 释放 skb 和 dgram
  <-- 返回 16，计算并打印 RTT
```

补充说明：

- `ipv4_route_lookup()` 将本机地址选到 `lo`，将外部单播选到已配置的 `eth0`。同网段的下一跳是目的地址，跨网段的下一跳是默认网关。没有可用路由时返回 `ENETUNREACH`。
- 用户态 `ping_send()` 以 `deadline = 0` 提交报文。ARP 未命中时，`sendto()` 将包挂入待发队列后立即返回，`ping` 用 `ppoll()` 等待应答及 `-W` 超时。内核 `icmp_echo()` 则向 `ipv4_output()` 传入绝对截止时间，先等待 ARP 解析，再等待匹配 `(peer, id, seq, payload)` 的 Echo Reply。
- **远端发来的 Echo Request**：`icmp_input()` 收到 `ICMP_ECHO` 后直接在原 `sk_buff` 上将类型改为 `ICMP_ECHOREPLY`、重算校验和，并调用 `ipv4_output(skb, dst, src, IPPROTO_ICMP, 0)`。这里必须传 `deadline = 0`，因为 `icmp_input()` 运行在 `net_worker` 线程中；若 `net_worker` 自身阻塞等待 ARP，将无法继续接收 ARP Reply 导致死锁。

## 端到端路径二：一次 UDP 双向收发

UDP 套接字同时覆盖本机回环和 `eth0` 外部收发两条路径，以 `tests/user/udp-network.c` 与 `tests/test_qemu_network.py` 的宿主机双向往返为例：

1. **宿主机经 `hostfwd=udp` 主动发往客体（`10.0.2.2 -> 10.0.2.15:42001`）**：
   - 客体先以 `SOCK_DGRAM | SOCK_NONBLOCK` 创建 UDP 套接字，并调用 `sys_bind()` 绑定 `10.0.2.15:42001`；`udp_bind()` 在关中断下检查 `(addr, port)` 冲突后挂入 `bindings[42001 % 64]`。
   - 宿主机向 QEMU 转发端口发送 17 字节与 1472 字节（MTU 1500 − 20B IPv4 − 8B UDP）数据报。QEMU 用户网络将以太网帧注入 `virtio-net` RX 队列，经 PLIC 中断 → `drain_rx()` → `netif_rx()` → `net_worker` → `ethernet_input()` → `ipv4_input()` → `udp_input()`。
   - `udp_input()` 校验至少 8 字节、UDP 长度字段与载荷一致、目的端口非 0，以及非零校验和（含 IPv4 伪首部）；随后 `skb_trim()` + `skb_pull(skb, 8)` 露出纯载荷，并在关中断区间调用 `find_binding(dst, port)` 查表后经 `inet_dgram_enqueue()` 入队并唤醒 `sock->readable`。
   - 客体从 `ppoll()` 醒来，调用 `recvfrom(..., MSG_TRUNC, &peer, &peer_len)` 取出载荷与对端地址，再用 `sendto()` 回发给 `peer`。
2. **客体主动发往宿主机（`10.0.2.15:<ephemeral> -> 10.0.2.2:<host_port>`）**：
   - 新建的未绑定 UDP 套接字调用 `sys_sendto()` 时，`sys_sendto()` 先用 `ipv4_alloc(8 + len)` 预留以太网（14B）+ IPv4（20B）+ UDP（8B）共 42 字节头部空间，把用户载荷拷入 `data + 8`，再调用 `udp_send()`。
   - `udp_send()` 在关中断区间查询路由，使用该路由的源地址计算 UDP 校验和。未绑定的套接字通过 `udp_bind()` 自动分配临时端口（`49152–65535`）并登记到端口表，以便匹配回包。
   - `udp_send()` 写入源/目的端口、长度和校验和（计算结果为 0 时按 RFC 768 写成 `0xffff`），随后交由 `ipv4_output(..., deadline = 0)`。若网关 `10.0.2.2` 已在 ARP 缓存中且未超过 60 秒 TTL，`arp_output()` 直接复制 MAC 并调用 `ethernet_output()` → `virtio_net_xmit()` 发出，无需排队。
3. **本机回环（`127.0.0.1` 或 `10.0.2.15`）**：
   - 路由选中 `lo` 后，经 `netdev_xmit()` → `loopback_xmit()` → `netif_rx()` 投递。`net_worker` 将回环包直接交给 `ipv4_input()`。
4. **套接字关闭**：
   - 当最后一个 fd 引用调用 `close()`（或进程退出回收 fd 表）时，`file_put()` 触发 `dgram_release()`：在关本地中断区间调用 `sock->ops->unbind(sock)` 从端口/ID 哈希表摘除，再遍历释放 `sock->rx` 中所有未读的 `inet_datagram` 与其持有的 `sk_buff`，最后 `kfree(sock)`。

## 报文所有权、阻塞点与失败语义

### 每段谁持有与释放 `sk_buff`

发送与接收都遵循**单一所有权转移**约定：凡是接受 `struct sk_buff *` 参数的下层函数，在成功和失败的所有返回路径上都无条件消费该 `skb`，调用者交出后不得再访问或重复释放。

| 阶段 | 分配者 | 当前持有者 | 正常移交去向 | 释放点 |
|---|---|---|---|---|
| 用户态发送封装 | `sys_sendto()`（`ipv4_alloc`） | `sys_sendto()` → `sock->ops->send()` → `ipv4_output()` | 拷贝失败直接释放；否则交给 `netdev_xmit(lo)` 或 `arp_output()` | 任一校验失败由当前层调用 `kfree_skb()` |
| 内核发送封装 | `icmp_echo()`、`send_arp()` | 对应发送函数 | `icmp_echo()` 交给 `ipv4_output()`；`send_arp()` 交给 `ethernet_output()` | `echo_waiters` 冲突或校验失败时释放 |
| ARP 待解析队列 | 上层发送路径 | `arp_entry.packets` 链表 | 收到应答时由 `complete()` 逐个移交给 `ethernet_output()` | 超时/发请求失败由 `complete()` 释放；带 `deadline` 的等待者中途超时或收信号时自行摘除并释放 |
| `virtio-net` 发送 | 上层发送路径 | `virtio_net_xmit()` | 帧字节复制到静态 `tx_buffers[id]`，硬件只 DMA 静态区 | `virtio_net_xmit()` 返回前**总是**立即 `kfree_skb()` |
| `lo` 发送与 RX 队列 | 上层发送路径或 `receive_frame()` | `rx_queue` 全局链表 | `net_rx_dequeue()` 将所有权交给 `net_worker` | `netif_rx()` 遇到 `dev == NULL` 或队列满（64）时立即释放 |
| 协议层解析 | 上述 `net_worker` 出队 | `ethernet_input()` → `ipv4_input()` → `arp_input()` / `icmp_input()` / `udp_input()` | `icmp_input()` 收到 Echo Request 时原地转交 `ipv4_output()`；匹配到用户套接字时转交 `inet_dgram_enqueue()` | 校验失败、协议不支持、`arp_input()` 处理结束、无匹配套接字或唤醒内核 `echo_waiter` 后均释放 |
| 套接字接收队列 | `inet_dgram_enqueue()` 包装为 `inet_datagram` | `sock->rx` 链表 | `dgram_receive()` 出队并拷贝载荷到用户态 | 套接字队列满（16）或 `kmalloc` 失败时直接释放；出队拷贝完毕或 `dgram_release()` 关闭时由 `free_datagram()` 释放 `skb` 和 `dgram` |

### 阻塞点与非阻塞边界

- **会阻塞的路径**：
  - `recvfrom()` / `read()`：当 `sock->rx` 为空且未设置 `O_NONBLOCK` 与 `MSG_DONTWAIT` 时，在关本地中断区间调用 `wait_event_interruptible(&sock->readable, ...)` 阻塞；收到新数据报被唤醒，收到未屏蔽且未忽略的信号时返回 `-EINTR`。
  - `ppoll()`：`dgram_poll()` 将任务登记到 `sock->readable`，无就绪事件时按相对超时与临时信号掩码阻塞，超时返回 `0`，被信号打断返回 `-EINTR`。
  - 内核 `icmp_echo()`：先在 `arp_output(..., deadline)` 上可中断定时等待 ARP 解析，再在 `waiter.wait` 上可中断定时等待 Echo Reply。
  - 内核 `net_worker`：空闲时在 `net_wait` 上等待新包或最早的 `arp_next_deadline()`。
- **不阻塞的路径**：
  - 用户态 `sendto()`（UDP 与 ICMP 均传 `deadline = 0`）：永远不会为了等待 ARP 或网卡 TX 槽位而睡眠；ARP 未命中时将报文挂入邻居等待队列并返回已接受的字节数，TX 槽满时直接返回 `-EAGAIN`。
  - `virtio_net_handle_interrupt()` 与 `net_worker` 的报文分发过程均不可阻塞；关中断保护区内仅做 O(1)/小定界表操作。

### 失败与错误码返回

| 入口 | 失败条件 | 返回值 / 行为 |
|---|---|---|
| `socket` | 非 `AF_INET`；非 `SOCK_DGRAM`（允许 `SOCK_NONBLOCK`）；非 `0`/`IPPROTO_UDP`/`IPPROTO_ICMP`；内存或 fd 不足 | `-EAFNOSUPPORT`、`-ESOCKTNOSUPPORT`、`-EPROTONOSUPPORT`、`-ENOMEM`、`-EMFILE` |
| `bind` | 非法 fd 或非套接字；`addrlen < 16` 或 `> 128`；用户指针故障；非 `AF_INET`；非本机非通配地址；重复绑定；端口/ID 已被占用 | `-EBADF`、`-ENOTSOCK`、`-EINVAL`、`-EFAULT`、`-EAFNOSUPPORT`、`-EADDRNOTAVAIL`、`-EADDRINUSE` |
| `sendto` | 未知 flags（仅允许 `MSG_DONTWAIT`）；载荷超 MTU（UDP > 1472B，ICMP > 1480B）；`dest == NULL`；UDP 目的端口为 0 或 ICMP 长度 < 8 / 非 Echo Request；目的非合法单播、无 `eth0` 或绑 `127.0.0.1` 发外部；临时端口/ID 耗尽或 `virtio-net` 16 个 TX 槽全忙；`lo` RX 队列满 64、ARP 8 槽全忙/单目标 4 包队列满/旧等待者尚未退出；网卡进入故障态 | `-ENOTSUP`、`-EMSGSIZE`、`-EDESTADDRREQ`、`-EINVAL`、`-EFAULT`、`-ENETUNREACH`、`-EADDRNOTAVAIL`、`-EAGAIN`、`-ENOSPC`、`-EIO`、`-ENOMEM`（底层均确保释放 `skb`） |
| `recvfrom` / `read` | 未知 flags（仅允许 `MSG_DONTWAIT \| MSG_TRUNC`）；负 `addrlen`；无数据且非阻塞；等待时收到信号；用户缓冲或地址写回故障 | `-ENOTSUP`、`-EINVAL`、`-EAGAIN`、`-EINTR`、`-EFAULT`。用户缓冲短于报文时截断并丢弃该数据报剩余字节，设置 `MSG_TRUNC` 时返回截断前的原始长度 |
| `write` | 未连接的数据报套接字调用 `write()` | `-EDESTADDRREQ` |
| ARP 超时与重解析 | 1 秒内未收到对应 ARP Reply | `arp_expire()` 将槽位置为 `ARP_FAILED`，释放 `packets` 中所有待发 `sk_buff`，唤醒带 `deadline` 的等待者返回 `-ETIMEDOUT`；用户态已提前返回的 `sendto()` 报文被静默丢弃。等待者退出后再次发送同一目标，会复用槽位重新发起广播 ARP Request |

## 与 Linux 实现的对照与取舍

| 维度 | Linux 做法 | Minux 当前实现与取舍 |
|---|---|---|
| `sk_buff` 结构 | 头结构体与数据区分离，支持克隆、共享计数、非线性分片页（`skb_shared_info`）与 `gso` | 单次 `kmalloc` 的连续线性缓冲区，无克隆、无分片页，严格单一所有权，足以覆盖 MTU 1500 的单播数据报 |
| RX 软中断与 NAPI | 中断顶半部关设备中断并调度 `NET_RX_SOFTIRQ`，NAPI 轮询按预算批处理 | 单核由 PLIC 中断中拷贝帧并入全局 `rx_queue`，由专用内核线程 `net_worker` 按 64 帧上限批量解包，避免在中断上下文跑整个协议栈 |
| 路由与地址配置 | FIB 路由表、多网卡、Netlink 动态配置 | 静态 `lo` 和单个 `eth0`，启动参数指定以太网地址、直连前缀及可选的默认网关 |
| 邻居子系统 | 完整 NUD 状态机（`INCOMPLETE`/`REACHABLE`/`STALE`/`DELAY`/`PROBE`）、多次重传与垃圾回收 | 固定 8 槽缓存、4 包待发队列、1 秒解析超时与 60 秒 TTL，超时后转 `ARP_FAILED` 并在下次发送时重新解析 |
| IPv4 与 ICMP | 支持分片与重组、IP 选项、TTL 递减转发和 ICMP 差错报文回传 | 仅处理标准 20 字节无选项、未分片单播报文（发送置 DF），不转发，仅支持 ICMP Echo Request/Reply |
| 套接字与 VFS | 独立的 `struct socket` / `struct sock` 层，支持 `connect`、套接字选项、TCP 流式状态机 | 复用 VFS `stream_operations` 直接挂载 `struct inet_dgram`，暂不支持 `connect`、TCP、DNS 与 DHCP（见 [路线图](ROADMAP.md#40-网络范围与后续计划)） |

## QEMU `eth0` 抓包与冷启动复现

构建脚本通过 QEMU 的 `filter-dump` 对象为 `eth0` 提供可选的原始以太网 `pcap` 抓包，输出标准 libpcap（`LINKTYPE_ETHERNET`）文件，可直接用 `tcpdump` 或 Wireshark 查看。

- `make run NET=1 PCAP=build/eth0.pcap`（仅传 `PCAP=...` 也会自动启用 `eth0`）：在交互运行中抓取 `eth0` 的全部收发以太网帧。
- `make test-network PCAP=build/test/network.pcap`：在独立 QEMU 用户网络验收中保存本次 `eth0` 抓包。
- `make -f tools/clion-debug.mk debug NET=1 PCAP=build/debug/eth0.pcap`：在 CLion / GDB 调试会话中同步抓包。

> 注意：`lo`（`127.0.0.1`）在内核内部直接回环到 `rx_queue`，不经过 `virtio-net`，因此不会出现在 `eth0` 抓包中。

### 冷启动复现一：网关 `ping`（ARP + ICMP）

从冷启动执行交互式网关 `ping` 并抓取 `eth0` 报文：

```bash
make run NET=1 PCAP=build/eth0.pcap
```

进入 `minux$` 提示符后运行：

```sh
ping -c 1 10.0.2.2
```

看到 `1 packets transmitted, 1 received` 后，按 `Ctrl-A` 再按 `x` 退出 QEMU，在宿主机查看抓包：

```bash
tcpdump -nn -e -r build/eth0.pcap
```

抓包中按时间顺序可以看到 4 帧（前两帧在冷启动 ARP 缓存为空时触发）：

1. `ARP, Request who-has 10.0.2.2 tell 10.0.2.15`（目的 MAC 为广播 `ff:ff:ff:ff:ff:ff`）
2. `ARP, Reply 10.0.2.2 is-at 52:55:0a:00:02:02`（单播回到 `eth0` MAC）
3. `IP 10.0.2.15 > 10.0.2.2: ICMP echo request, id ..., seq 1, length 16`
4. `IP 10.0.2.2 > 10.0.2.15: ICMP echo reply, id ..., seq 1, length 16`

### 冷启动复现二：网关 `ping` 与宿主机双向 UDP 往返（ARP + ICMP + UDP）

要从冷启动一次复现网关 `ping` 以及宿主机与客体两个方向的 UDP 往返（覆盖 17 字节短包和 1472 字节 MTU 上限），执行：

```bash
make test-network PCAP=build/test/network.pcap
```

该命令启动全新的自测内核（`minux.test=network`），按顺序完成：

1. 内核 `ICMP gateway` 向 `10.0.2.2` 发送 Echo Request（冷启动首次触发对网关的 ARP 解析）。
2. `/test/udp-network` 绑定 `10.0.2.15:42001`，接收宿主机经 QEMU `hostfwd=udp` 发来的 17B / 1472B UDP 数据报并原样回发；随后客体使用临时端口向宿主机监听端口（经 `10.0.2.2`）主动发起 17B / 1472B 往返。
3. 进入 shell 执行 `ping -c 1 127.0.0.1`、`ping -c2 -W1 10.0.2.2`、`ping -c 1 -W 1 10.0.2.99`（无应答，触发同网段 ARP 广播与超时）以及 Ctrl-C 中断的连续 `ping`。
4. 通过 shell 的 `udpcat` 把宿主机发来的 0、17 和 1472 字节 UDP 负载接到回环，再经 `tee` 写入临时磁盘并传给 `cksum`。客体将文件读回并发往宿主机，脚本逐字节对比。随后以只读方式重启同一镜像，在 shell 核对文件字节和校验值。另测接收超时、Ctrl-C 后端口重绑以及超长输入拒绝。 [交互式 `udpcat` 用法](BUILD.md#用-udpcat-和宿主机交换数据报)

运行完成后在宿主机检查抓包：

```bash
tcpdump -nn -e -r build/test/network.pcap
```

可在抓包中逐一对应到：

- 首次网关 ARP 解析：`ARP, Request who-has 10.0.2.2 tell 10.0.2.15` 与 `ARP, Reply 10.0.2.2 is-at ...`。
- 网关 ICMP 往返：`10.0.2.15 > 10.0.2.2: ICMP echo request` 与 `10.0.2.2 > 10.0.2.15: ICMP echo reply`（内核探测与 shell `ping` 均可见）。
- 双向 UDP 往返：`10.0.2.2.<port> > 10.0.2.15.42001: UDP, length 17` / `length 1472` 及客体回包，以及 `10.0.2.15.<ephemeral> > 10.0.2.2.<host_port>: UDP, length 17` / `length 1472` 及宿主机回包。
- 无应答同网段探测：`ARP, Request who-has 10.0.2.99 tell 10.0.2.15`。

`tests/test_qemu_network.py` 也会在每次 `make test-network` / `make test` 中自动校验 QEMU `filter-dump` 输出的 `pcap` 文件，确认包含上述 ARP、ICMP 与双向 UDP 报文。

## 验证与回归

网络子系统的自动化回归分布在以下测试套件中：

- 基础缓冲与回环：`test_skbuff`、`test_loopback`（[tests/test_net.c](../tests/test_net.c)）验证头尾边界、`NET_RX_QUEUE_LIMIT` 满队丢弃与页帧/slab 回收。
- 网卡中断与链路层：`test_virtio_net`（[tests/test_virtio_net.c](../tests/test_virtio_net.c)）配对 `tests/test_uart_irq.py` 的原始以太网套接字，完成 64 帧（60B / 1514B 交替）环绕收发与 TX 描述符回收。
- IPv4、ICMP 与 ARP 完整生命周期：`test_ipv4` 与 `test_arp`（[tests/test_ipv4.c](../tests/test_ipv4.c)）验证校验和、回环 MTU 边界、同网段 ARP 排队上限与应答派发、畸形帧丢弃、跨网段网关 ARP 首次 1 秒超时（`-ETIMEDOUT`），以及**超时后再次发送重新发起 ARP 请求、收到网关应答后发出队列中所有待发包、缓存复用、队列与 TX 描述符排空及 buddy/slab 计数恢复**。
- 套接字与 QEMU 用户网络：`test_udp_interrupt`（[tests/test_udp.c](../tests/test_udp.c)）、`user UDP`、`user ICMP`、`ICMP gateway` 与 `UDP user network`（[tests/test_user_wait.c](../tests/test_user_wait.c)、[tests/test_qemu_network.py](../tests/test_qemu_network.py)）验证阻塞信号中断、双向 UDP 负载、shell `ping` 交互及 `eth0` `pcap` 抓包完整性。
- 静态地址与直连路由：同一网络脚本用原始以太网分别验证 `192.168.77.2/24` 和 `192.168.77.2/26`，核对 ARP、ICMP、双向 UDP 和无默认网关时的跨网段错误。
