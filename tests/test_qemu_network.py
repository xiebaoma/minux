"""Check ICMP and both UDP directions through QEMU user networking."""

import argparse
from contextlib import nullcontext
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time


PROMPT = rb"minux\$ "
HOST = "127.0.0.1"
GUEST = "10.0.2.15"
GUEST_BYTES = bytes((10, 0, 2, 15))
GATEWAY_BYTES = bytes((10, 0, 2, 2))
GUEST_PORT = 42001
UDP_LENGTHS = (17, 1472)
INBOUND_SEED = 0x31
OUTBOUND_SEED = 0xa7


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


def test_session(qemu, client, listener, forward, verbose):
    deadline = time.monotonic() + 15
    output = bytearray()

    def read_chunk(waiting_for="QEMU shutdown"):
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([qemu.stdout], [], [], left)[0]:
            raise RuntimeError(f"timed out waiting for {waiting_for}")
        chunk = os.read(qemu.stdout.fileno(), 4096)
        output.extend(chunk)
        if verbose and chunk:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        return chunk

    def wait_for(pattern, start=0):
        regex = re.compile(pattern)
        while not (match := regex.search(output, start)):
            if not read_chunk(repr(pattern)):
                raise RuntimeError(f"QEMU exited before {pattern!r}")
        return match

    def send(data):
        qemu.stdin.write(data)
        qemu.stdin.flush()

    def start_ping(arguments, start):
        send(b"ping " + arguments + b"\n")
        return wait_for(rb"user task (\d+): exec /bin/ping\r\n", start)

    def wait_exit(proc, status, start):
        return wait_for(rb"user task " + proc[1] + rb": exit " + status + rb"\r\n", start).end()

    try:
        kernel = wait_for(rb"\[       OK \] ICMP gateway \(\d+/\d+\)\r\n")
        ready = wait_for(rb"UDP network ready\r\n", kernel.end())
        exchange_udp(client, listener, forward, deadline)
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
        wait_for(PROMPT, echoed.end())

        send(b"\x04")
        while read_chunk():
            pass
        if qemu.wait(timeout=max(0.1, deadline - time.monotonic())):
            raise RuntimeError("QEMU returned a nonzero status")
    except (OSError, RuntimeError, subprocess.TimeoutExpired):
        if not verbose:
            sys.stderr.buffer.write(output[-6000:])
        raise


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
    if udp_in != expected_sizes or udp_in_reply != expected_sizes:
        raise RuntimeError(f"pcap missing hostfwd UDP lengths: in={sorted(udp_in)}, reply={sorted(udp_in_reply)}")
    if udp_out != expected_sizes or udp_out_reply != expected_sizes:
        raise RuntimeError(f"pcap missing guest-initiated UDP lengths: out={sorted(udp_out)}, reply={sorted(udp_out_reply)}")


def main(args):
    print("[ QEMU user network ]", flush=True)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as listener:
        client.bind((HOST, 0))
        listener.bind((HOST, 0))
        listener_port = listener.getsockname()[1]
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reserved:
            reserved.bind((HOST, 0))
            forward = reserved.getsockname()
        pcap_ctx = nullcontext(None) if args.pcap else tempfile.TemporaryDirectory(prefix="minux-pcap-")
        with pcap_ctx as tmpdir:
            pcap_path = Path(args.pcap) if args.pcap else Path(tmpdir) / "eth0.pcap"
            pcap_path.parent.mkdir(parents=True, exist_ok=True)
            pcap_arg = str(pcap_path).replace(",", ",,")
            # The forward is bound by QEMU, so release its temporary port just before launch.
            command = args.qemu + [
                "-netdev", f"user,id=test-net,ipv6=off,hostfwd=udp:{HOST}:{forward[1]}-{GUEST}:{GUEST_PORT}",
                "-device", "virtio-net-device,netdev=test-net",
                "-object", f"filter-dump,id=test-pcap,netdev=test-net,file={pcap_arg}",
            ]
            qemu = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT)
            try:
                test_session(qemu, client, listener, forward, args.verbose)
            finally:
                if qemu.poll() is None:
                    qemu.terminate()
                    try:
                        qemu.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        qemu.kill()
                        qemu.wait()
            verify_pcap(pcap_path, listener_port)
    print("[       OK ] ICMP Echo Reply from the QEMU gateway (10.0.2.2)")
    print("[       OK ] UDP guest-initiated and hostfwd round trips (17 and 1472 bytes each)")
    print("[       OK ] UDP queues drained and page frames and slab objects restored")
    print("[       OK ] shell ping (loopback, gateway, count, RTT, timeout and Ctrl-C)")
    print("[       OK ] eth0 pcap capture recorded ARP, ICMP and UDP frames")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--pcap", help="save QEMU eth0 capture to this pcap path")
    parser.add_argument("qemu", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.qemu:
        parser.error("missing QEMU command")
    try:
        main(args)
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        raise SystemExit(f"[  FAILED  ] QEMU user network: {exc}") from exc
