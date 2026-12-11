"""Check ICMP and both UDP directions through QEMU user networking."""

import argparse
import os
from pathlib import Path
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

from test_uart_irq import NET_MAC, NET_PEER_MAC, arp_frame, internet_checksum, read_net_frame, send_net_frames


PROMPT = rb"minux\$ "
HOST = "127.0.0.1"
GUEST = "10.0.2.15"
GUEST_BYTES = bytes((10, 0, 2, 15))
GATEWAY_BYTES = bytes((10, 0, 2, 2))
GUEST_PORT = 42001
UDP_LENGTHS = (17, 1472)
INBOUND_SEED = 0x31
OUTBOUND_SEED = 0xa7
LOOP_PORT = 42002
UDPCAT_LENGTHS = (0, *UDP_LENGTHS)


def udp_payload(size, seed, listener_port):
    return listener_port.to_bytes(2, "big") + bytes((seed + i * 17) & 255 for i in range(2, size))


def receive_udp(sock, expected, direction, deadline):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise RuntimeError(f"{direction} exceeded the network test deadline")
    sock.settimeout(min(remaining, 3))
    try:
        data, peer = sock.recvfrom(65535)
    except socket.timeout as exc:
        raise RuntimeError(f"{direction} timed out awaiting {len(expected)} bytes") from exc
    if data != expected:
        raise RuntimeError(f"{direction} payload mismatch ({len(data)} received, {len(expected)} expected)")
    return peer


def exchange_udp(client, listener, forward, deadline):
    listener_port = listener.getsockname()[1]
    for size in UDP_LENGTHS:
        payload = udp_payload(size, INBOUND_SEED, listener_port)
        client.sendto(payload, forward)
        if receive_udp(client, payload, "hostfwd UDP reply", deadline) != forward:
            raise RuntimeError("hostfwd UDP reply came from an unexpected endpoint")

    origin = None
    for size in UDP_LENGTHS:
        payload = udp_payload(size, OUTBOUND_SEED, listener_port)
        peer = receive_udp(listener, payload, "guest-initiated UDP", deadline)
        if peer[0] != HOST or (origin and origin != peer):
            raise RuntimeError("guest-initiated UDP changed its source endpoint")
        origin = peer
        listener.sendto(payload, peer)


class Console:
    def __init__(self, qemu, verbose):
        self.qemu = qemu
        self.verbose = verbose
        self.deadline = time.monotonic() + 15
        self.output = bytearray()

    def read_chunk(self, waiting_for="QEMU shutdown"):
        left = self.deadline - time.monotonic()
        if left <= 0 or not select.select([self.qemu.stdout], [], [], left)[0]:
            raise RuntimeError(f"timed out waiting for {waiting_for}")
        chunk = os.read(self.qemu.stdout.fileno(), 4096)
        self.output.extend(chunk)
        if self.verbose and chunk:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        return chunk

    def wait_for(self, pattern, start=0):
        regex = re.compile(pattern)
        while not (match := regex.search(self.output, start)):
            if not self.read_chunk(repr(pattern)):
                raise RuntimeError(f"QEMU exited before {pattern!r}")
        return match

    def send(self, data):
        self.qemu.stdin.write(data)
        self.qemu.stdin.flush()

    def command(self, command, start):
        self.send(command + b"\n")
        prompt = self.wait_for(PROMPT, start)
        return bytes(self.output[start:prompt.start()]), prompt.end()


def run_qemu(command, verbose, test, *, pass_fds=()):
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, pass_fds=pass_fds) as qemu:
        console = Console(qemu, verbose)
        try:
            test(console)
            console.send(b"\x04")
            while console.read_chunk():
                pass
            if qemu.wait(timeout=max(0.1, console.deadline - time.monotonic())):
                raise RuntimeError("QEMU returned a nonzero status")
        except (OSError, RuntimeError, subprocess.SubprocessError):
            if not verbose:
                sys.stderr.buffer.write(console.output[-6000:])
            raise
        finally:
            if qemu.poll() is None:
                qemu.terminate()
                try:
                    qemu.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    qemu.kill()
                    qemu.wait()


def udpcat_payload(size):
    return bytes((INBOUND_SEED + i * 17) & 255 for i in range(size))


def udpcat_path(size):
    return f"/disk/udp-{size}".encode()


def checksum(data):
    result = subprocess.run(["cksum"], input=data, capture_output=True, timeout=3, check=True)
    return b" ".join(result.stdout.split())


def require_exits(output, commands, status=0):
    pids = re.findall(rb"user task (\d+): exec /bin/(\w+)\r\n", output)
    if sorted(name for _, name in pids) != sorted(commands):
        raise RuntimeError(f"unexpected shell processes: {pids!r}")
    for pid, name in pids:
        if b"user task %s: exit %d\r\n" % (pid, status) not in output:
            raise RuntimeError(f"{name!r} did not exit with status {status}")


def check_udpcat(console, client, listener, forward, prompt):
    receive = f"udpcat -l {GUEST} {GUEST_PORT}".encode()
    loop_send = f"udpcat 127.0.0.1 {LOOP_PORT}".encode()
    loop_receive = f"udpcat -l -W 3 127.0.0.1 {LOOP_PORT}".encode()
    send_to_host = f"udpcat 10.0.2.2 {listener.getsockname()[1]}".encode()
    exec_udp = rb"user task (\d+): exec /bin/udpcat\r\n"

    console.send(receive + b"\n")
    waiting = console.wait_for(exec_udp, prompt)
    # The exec trace precedes the bind and ppoll calls. Give the guest a few ticks.
    time.sleep(0.05)
    console.send(b"\x03")
    killed = console.wait_for(rb"user task " + waiting[1] + rb": signal 2\r\n", waiting.end())
    prompt = console.wait_for(PROMPT, killed.end()).end()

    for size in UDPCAT_LENGTHS:
        payload, path = udpcat_payload(size), udpcat_path(size)
        pipeline = b" | ".join((receive, loop_send, loop_receive, b"tee " + path, b"cksum"))
        console.send(pipeline + b"\n")
        started = prompt
        for _ in range(3):
            started = console.wait_for(exec_udp, started).end()
        time.sleep(0.05)
        client.sendto(payload, forward)
        done = console.wait_for(PROMPT, started)
        output = bytes(console.output[prompt:done.start()])
        require_exits(output, (b"udpcat", b"udpcat", b"udpcat", b"tee", b"cksum"))
        if b"\r\n" + checksum(payload) + b"\r\n" not in output:
            raise RuntimeError(f"udpcat pipeline checksum mismatch for {size} bytes")

        output, prompt = console.command(send_to_host + b" < " + path, done.end())
        require_exits(output, (b"udpcat",))
        receive_udp(listener, payload, "udpcat guest-initiated UDP", console.deadline)

    output, prompt = console.command(b"cp " + udpcat_path(1472) + b" /tmp/oversize", prompt)
    require_exits(output, (b"cp",))
    output, prompt = console.command(b"echo >> /tmp/oversize", prompt)
    require_exits(output, (b"echo",))
    output, prompt = console.command(send_to_host + b" < /tmp/oversize", prompt)
    require_exits(output, (b"udpcat",), 2)
    if b"udpcat: input exceeds 1472 bytes\r\n" not in output or select.select([listener], [], [], 0.05)[0]:
        raise RuntimeError("udpcat did not reject oversized stdin without sending a datagram")

    started = time.monotonic()
    output, prompt = console.command(b"udpcat -l -W 1 127.0.0.1 42002", prompt)
    require_exits(output, (b"udpcat",), 1)
    if b"udpcat: receive timed out\r\n" not in output or time.monotonic() - started < 0.85:
        raise RuntimeError("udpcat did not honor its one-second receive timeout")

    for args in (b"localhost 42002", b"127.0.0.256 42002", b"127.0.0.1 0",
                 b"127.0.0.1 65536", b"-W 1 127.0.0.1 42002", b"-l -W 0 127.0.0.1 42002"):
        output, prompt = console.command(b"udpcat " + args, prompt)
        require_exits(output, (b"udpcat",), 2)
        if b"usage: udpcat" not in output:
            raise RuntimeError(f"udpcat did not diagnose invalid arguments {args!r}")


def check_udpcat_disk(console):
    prompt = console.wait_for(PROMPT).end()
    for size in UDPCAT_LENGTHS:
        path, payload = udpcat_path(size), udpcat_payload(size)
        output, prompt = console.command(b"cat " + path, prompt)
        cat = re.search(rb"user task (\d+): exec /bin/cat\r\n", output)
        # OpenSBI inserts CR before LF when writing the serial console.
        serial_payload = payload.replace(b"\n", b"\r\n")
        if not cat or output[cat.end():] != serial_payload + b"user task " + cat[1] + b": exit 0\r\n":
            raise RuntimeError(f"rebooted udpcat file byte mismatch for {size} bytes")
        output, prompt = console.command(b"cksum " + path, prompt)
        require_exits(output, (b"cksum",))
        if b"\r\n" + checksum(payload) + b" " + path + b"\r\n" not in output:
            raise RuntimeError(f"rebooted udpcat cksum mismatch for {size} bytes")


def test_session(console, client, listener, forward):
    send, wait_for = console.send, console.wait_for

    def start_ping(arguments, start):
        send(b"ping " + arguments + b"\n")
        return wait_for(rb"user task (\d+): exec /bin/ping\r\n", start)

    def wait_exit(proc, status, start):
        return wait_for(rb"user task " + proc[1] + rb": exit " + status + rb"\r\n", start).end()

    kernel = wait_for(rb"\[       OK \] ICMP gateway \(\d+/\d+\)\r\n")
    ready = wait_for(rb"UDP network ready\r\n", kernel.end())
    exchange_udp(client, listener, forward, console.deadline)
    udp = wait_for(rb"\[       OK \] UDP user network \(\d+/\d+\)\r\n", ready.end())
    summary = wait_for(rb"==== (\d+)/(\d+) passed, all OK ====", udp.end())
    if summary[1] != summary[2]:
        raise RuntimeError("kernel selftest count mismatch")
    prompt = wait_for(PROMPT, summary.end()).end()

    loop = start_ping(b"-c 1 127.0.0.1", prompt)
    got = wait_for(rb"bytes from 127\.0\.0\.1: icmp_seq=1 time=\d+\.\d{3} ms\r\n", loop.end())
    totals = wait_for(rb"1 packets transmitted, 1 received\r\n", got.end())
    prompt = wait_for(PROMPT, wait_exit(loop, b"0", totals.end())).end()

    gateway = start_ping(b"-c2 -W1 10.0.2.2", prompt)
    first = wait_for(rb"bytes from 10\.0\.2\.2: icmp_seq=1 time=\d+\.\d{3} ms\r\n", gateway.end())
    second = wait_for(rb"bytes from 10\.0\.2\.2: icmp_seq=2 time=\d+\.\d{3} ms\r\n", first.end())
    totals = wait_for(rb"2 packets transmitted, 2 received\r\n", second.end())
    prompt = wait_for(PROMPT, wait_exit(gateway, b"0", totals.end())).end()

    started = time.monotonic()
    silent = start_ping(b"-c 1 -W 1 10.0.2.99", prompt)
    expired = wait_for(rb"Request timeout for icmp_seq=1\r\n", silent.end())
    if time.monotonic() - started < 0.85:
        raise RuntimeError("ping timed out before its one-second wait")
    totals = wait_for(rb"1 packets transmitted, 0 received\r\n", expired.end())
    prompt = wait_for(PROMPT, wait_exit(silent, b"1", totals.end())).end()

    invalid = start_ping(b"127.0.0.256", prompt)
    usage = wait_for(rb"usage: ping", invalid.end())
    prompt = wait_for(PROMPT, wait_exit(invalid, b"2", usage.end())).end()

    continuous = start_ping(b"10.0.2.2", prompt)
    got = wait_for(rb"bytes from 10\.0\.2\.2: icmp_seq=1 time=\d+\.\d{3} ms\r\n", continuous.end())
    send(b"\x03")
    killed = wait_for(rb"user task " + continuous[1] + rb": signal 2\r\n", got.end())
    prompt = wait_for(PROMPT, killed.end()).end()
    send(b"echo after-ping\n")
    echoed = wait_for(rb"\r\nafter-ping\r\n", prompt)
    prompt = wait_for(PROMPT, echoed.end()).end()
    check_udpcat(console, client, listener, forward, prompt)


def read_pcap_frames(path):
    data = Path(path).read_bytes()
    if len(data) < 24:
        raise RuntimeError(f"pcap file {path} is truncated ({len(data)} bytes)")
    magic = data[:4]
    if magic in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1"):
        endian = "<"
    elif magic in (b"\xa1\xb2\xc3\xd4", b"\xa1\xb2\x3c\x4d"):
        endian = ">"
    else:
        raise RuntimeError(f"unexpected pcap magic {magic!r}")
    _, _, _, _, _, linktype = struct.unpack(endian + "HHiiii", data[4:24])
    if linktype != 1:
        raise RuntimeError(f"expected Ethernet pcap linktype 1, got {linktype}")
    frames = []
    offset = 24
    while offset < len(data):
        if offset + 16 > len(data):
            raise RuntimeError("truncated pcap packet header")
        _, _, incl_len, orig_len = struct.unpack(endian + "IIII", data[offset:offset + 16])
        offset += 16
        if offset + incl_len > len(data) or incl_len > orig_len:
            raise RuntimeError("truncated pcap packet payload")
        frames.append(data[offset:offset + incl_len])
        offset += incl_len
    return frames


def verify_pcap(path, listener_port):
    frames = read_pcap_frames(path)
    arp_req = arp_reply = False
    icmp_req = icmp_reply = False
    udp_in = set()
    udp_in_reply = set()
    udp_out = set()
    udp_out_reply = set()

    for frame in frames:
        if len(frame) < 14:
            continue
        ethertype = struct.unpack("!H", frame[12:14])[0]
        payload = frame[14:]
        if ethertype == 0x0806 and len(payload) >= 28:
            htype, ptype, hlen, plen, op = struct.unpack("!HHBBH", payload[:8])
            if (htype, ptype, hlen, plen) == (1, 0x0800, 6, 4):
                spa, tpa = payload[14:18], payload[24:28]
                if op == 1 and spa == GUEST_BYTES and tpa == GATEWAY_BYTES:
                    arp_req = True
                elif op == 2 and spa == GATEWAY_BYTES and tpa == GUEST_BYTES:
                    arp_reply = True
        elif ethertype == 0x0800 and len(payload) >= 20 and payload[0] == 0x45:
            total_len = struct.unpack("!H", payload[2:4])[0]
            if total_len < 20 or total_len > len(payload):
                continue
            proto = payload[9]
            src, dst = payload[12:16], payload[16:20]
            body = payload[20:total_len]
            if proto == 1 and len(body) >= 8 and body[1] == 0:
                if body[0] == 8 and src == GUEST_BYTES and dst == GATEWAY_BYTES:
                    icmp_req = True
                elif body[0] == 0 and src == GATEWAY_BYTES and dst == GUEST_BYTES:
                    icmp_reply = True
            elif proto == 17 and len(body) >= 8:
                sport, dport, ulen = struct.unpack("!HHH", body[:6])
                if ulen != len(body):
                    continue
                data_len = ulen - 8
                if src == GATEWAY_BYTES and dst == GUEST_BYTES and dport == GUEST_PORT:
                    udp_in.add(data_len)
                elif src == GUEST_BYTES and dst == GATEWAY_BYTES and sport == GUEST_PORT:
                    udp_in_reply.add(data_len)
                elif src == GUEST_BYTES and dst == GATEWAY_BYTES and dport == listener_port:
                    udp_out.add(data_len)
                elif src == GATEWAY_BYTES and dst == GUEST_BYTES and sport == listener_port:
                    udp_out_reply.add(data_len)

    expected_sizes = set(UDP_LENGTHS)
    if not (arp_req and arp_reply):
        raise RuntimeError("pcap missing gateway ARP request/reply")
    if not (icmp_req and icmp_reply):
        raise RuntimeError("pcap missing gateway ICMP Echo request/reply")
    if udp_in != set(UDPCAT_LENGTHS) or udp_in_reply != expected_sizes:
        raise RuntimeError(f"pcap missing hostfwd UDP lengths: in={sorted(udp_in)}, reply={sorted(udp_in_reply)}")
    if udp_out != set(UDPCAT_LENGTHS) or udp_out_reply != expected_sizes:
        raise RuntimeError(f"pcap missing guest-initiated UDP lengths: out={sorted(udp_out)}, reply={sorted(udp_out_reply)}")


def send_peer_ipv4(net, src, dst, protocol, payload):
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 0, 0x4000, 64,
                     protocol, 0, src, dst)
    ip = ip[:10] + struct.pack("!H", internet_checksum(ip)) + ip[12:]
    frame = NET_MAC + NET_PEER_MAC + b"\x08\x00" + ip + payload
    send_net_frames(net, [frame.ljust(60, b"\0")])


def receive_guest_ipv4(reply, src, dst, protocol):
    frame = read_net_frame(reply)
    ip = frame[14:34]
    if (frame[:14] != NET_PEER_MAC + NET_MAC + b"\x08\x00" or len(ip) != 20 or
            ip[0] != 0x45 or ip[9] != protocol or ip[12:20] != src + dst or internet_checksum(ip)):
        raise RuntimeError(f"unexpected guest IPv4 frame: {frame.hex()}")
    length = int.from_bytes(ip[2:4], "big")
    if not 20 <= length <= len(frame) - 14:
        raise RuntimeError("invalid guest IPv4 total length")
    return frame[34:14 + length]


def check_static_lan(console, net, reply, offlink):
    guest = socket.inet_aton("192.168.77.2")
    peer = socket.inet_aton("192.168.77.1")
    prompt = console.wait_for(PROMPT).end()
    output, prompt = console.command(b"ping -c 1 " + offlink.encode(), prompt)
    require_exits(output, (b"ping",), 2)
    if b"ping: Network is unreachable\r\n" not in output:
        raise RuntimeError("off-link traffic should fail immediately without a default route")

    output, prompt = console.command(b"ping -c 1 192.168.77.2", prompt)
    require_exits(output, (b"ping",))
    console.send(b"ping -c 1 -W 3 192.168.77.1\n")
    if read_net_frame(reply) != arp_frame(NET_MAC, guest, None, peer):
        raise RuntimeError("configured local address or directly connected next hop is wrong")
    send_net_frames(net, [arp_frame(NET_PEER_MAC, peer, NET_MAC, guest)])
    request = receive_guest_ipv4(reply, guest, peer, 1)
    if len(request) < 8 or request[:2] != b"\x08\x00" or internet_checksum(request):
        raise RuntimeError("invalid ICMP Echo Request on the configured subnet")
    echo = b"\0" * 4 + request[4:]
    echo = echo[:2] + struct.pack("!H", internet_checksum(echo)) + echo[4:]
    send_peer_ipv4(net, peer, guest, 1, echo)
    done = console.wait_for(PROMPT, prompt)
    require_exits(console.output[prompt:done.start()], (b"ping",))
    prompt = done.end()

    console.send(b"udpcat -l -W 3 192.168.77.2 42001 | udpcat 192.168.77.1 42002\n")
    exec_udp = rb"user task \d+: exec /bin/udpcat\r\n"
    started = console.wait_for(exec_udp, prompt).end()
    started = console.wait_for(exec_udp, started).end()
    # Allow the receiving process to bind after the exec trace.
    time.sleep(0.05)
    payload = b"static\x00IPv4"
    udp = struct.pack("!HHHH", 42002, 42001, 8 + len(payload), 0) + payload
    send_peer_ipv4(net, peer, guest, 17, udp)
    echo = receive_guest_ipv4(reply, guest, peer, 17)
    if len(echo) != len(udp) or echo[8:] != payload:
        raise RuntimeError("UDP round trip changed the payload")
    source, dest, length, checksum = struct.unpack("!HHHH", echo[:8])
    pseudo = guest + peer + struct.pack("!BBH", 0, 17, len(echo))
    if not source or dest != 42002 or length != len(echo) or not checksum or internet_checksum(pseudo + echo):
        raise RuntimeError("invalid UDP reply on the configured subnet")
    done = console.wait_for(PROMPT, started)
    require_exits(console.output[prompt:done.start()], (b"udpcat", b"udpcat"))


def run_static_lan(qemu, verbose, prefix, offlink):
    net, peer = socket.socketpair()
    with net, peer, net.makefile("rb") as reply:
        net.settimeout(4)
        command = qemu + [
            "-append", f"minux.test=ext2-shell minux.ip=192.168.77.2/{prefix}",
            "-netdev", f"socket,id=static-net,fd={peer.fileno()}",
            "-device", f"virtio-net-device,netdev=static-net,mac={NET_MAC.hex(':')}",
        ]
        run_qemu(command, verbose, lambda console: check_static_lan(console, net, reply, offlink),
                 pass_fds=(peer.fileno(),))


def main(args):
    print("[ QEMU user network ]", flush=True)
    with tempfile.TemporaryDirectory(prefix="minux-network-") as tmpdir, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as listener:
        image = Path(tmpdir) / "disk.ext2"
        shutil.copyfile(args.disk, image)
        drive = str(image).replace(",", ",,")
        pcap_path = Path(args.pcap) if args.pcap else Path(tmpdir) / "eth0.pcap"
        pcap_path.parent.mkdir(parents=True, exist_ok=True)
        pcap_arg = str(pcap_path).replace(",", ",,")
        client.bind((HOST, 0))
        listener.bind((HOST, 0))
        listener_port = listener.getsockname()[1]
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reserved:
            reserved.bind((HOST, 0))
            forward = reserved.getsockname()
        # The forward is bound by QEMU, so release its temporary port just before launch.
        command = [arg.replace("{image}", drive) for arg in args.qemu] + [
            "-append", "minux.test=network",
            "-netdev", f"user,id=test-net,ipv6=off,hostfwd=udp:{HOST}:{forward[1]}-{GUEST}:{GUEST_PORT}",
            "-device", "virtio-net-device,netdev=test-net",
            "-object", f"filter-dump,id=test-pcap,netdev=test-net,file={pcap_arg}",
        ]
        run_qemu(command, args.verbose, lambda console: test_session(console, client, listener, forward))
        verify_pcap(pcap_path, listener_port)
        reboot = [arg.replace("{image}", drive + ",readonly=on") for arg in args.qemu]
        run_qemu(reboot + ["-append", "minux.test=ext2-shell"], args.verbose, check_udpcat_disk)
        run_static_lan(reboot, args.verbose, 24, "192.168.78.1")
        run_static_lan(reboot, args.verbose, 26, "192.168.77.65")
    print("[       OK ] ICMP Echo Reply from the QEMU gateway (10.0.2.2)")
    print("[       OK ] UDP guest-initiated and hostfwd round trips (17 and 1472 bytes each)")
    print("[       OK ] UDP queues drained and page frames and slab objects restored")
    print("[       OK ] shell ping (loopback, gateway, count, RTT, timeout and Ctrl-C)")
    print("[       OK ] shell udpcat (loopback and host UDP, 0/17/1472 bytes, oversize, timeout and Ctrl-C rebind)")
    print("[       OK ] udpcat | tee | cksum (file bytes and cksum match after read-only reboot)")
    print("[       OK ] eth0 pcap capture recorded ARP, ICMP and UDP frames")
    print("[       OK ] Static IPv4 /24 and /26 (ARP, ICMP, UDP and no off-link route)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--pcap", help="save QEMU eth0 capture to this pcap path")
    parser.add_argument("--disk", type=Path, required=True, help="unmodified ext2 template")
    parser.add_argument("qemu", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not any(arg.endswith("file={image}") for arg in args.qemu):
        parser.error("the QEMU boot drive must use file={image}")
    try:
        main(args)
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        raise SystemExit(f"[  FAILED  ] QEMU user network: {exc}") from exc
