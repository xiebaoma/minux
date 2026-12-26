"""Shared payload, byte-comparison, loopback and PCAP helpers for Minux network tests."""

from pathlib import Path
import re
import socket
import struct
import subprocess
import time


PROMPT = b"minux$ "
UDP_LENGTHS = (17, 1472)
UDPCAT_LENGTHS = (0, *UDP_LENGTHS)
INBOUND_SEED = 0x31
OUTBOUND_SEED = 0xa7


def udpcat_payload(size, seed=INBOUND_SEED):
    return bytes((seed + i * 17) & 255 for i in range(size))


def tty_udp_payload(size, seed=INBOUND_SEED, line_width=64):
    """Deterministic multi-line printable ASCII payload of exact byte length."""
    if not size:
        return b""
    out = bytearray(size)
    for i in range(size):
        if (i + 1) % line_width == 0 or i == size - 1:
            out[i] = 0x0a
        else:
            out[i] = 0x21 + ((seed + i * 17) % 94)
    return bytes(out)


def checksum(data):
    result = subprocess.run(["cksum"], input=data, capture_output=True, timeout=5, check=True)
    return b" ".join(result.stdout.split())


def compare_bytes(actual, expected, label):
    if len(actual) != len(expected):
        raise RuntimeError(f"{label}: length {len(actual)}, expected {len(expected)}")
    if actual != expected:
        offset = next(i for i, (a, b) in enumerate(zip(actual, expected)) if a != b)
        raise RuntimeError(
            f"{label}: byte {offset} is 0x{actual[offset]:02x}, expected 0x{expected[offset]:02x}"
        )


def receive_udp(sock, expected, direction, deadline, *, timeout=3.0):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise RuntimeError(f"{direction} exceeded the network test deadline")
    sock.settimeout(min(remaining, timeout))
    try:
        data, peer = sock.recvfrom(65535)
    except socket.timeout as exc:
        raise RuntimeError(f"{direction} timed out awaiting {len(expected)} bytes") from exc
    compare_bytes(data, expected, direction)
    return peer


def _read_pcapng_records(data):
    records = []
    interfaces = []
    offset = 0
    endian = "<"
    while offset + 12 <= len(data):
        if data[offset:offset + 4] == b"\x0a\x0d\x0d\x0a":
            if offset + 28 > len(data):
                raise RuntimeError("truncated pcapng section header")
            bom = data[offset + 8:offset + 12]
            if bom == b"\x4d\x3c\x2b\x1a":
                endian = "<"
            elif bom == b"\x1a\x2b\x3c\x4d":
                endian = ">"
            else:
                raise RuntimeError(f"unexpected pcapng byte-order magic {bom!r}")
            block_type = 0x0a0d0d0a
            block_len = struct.unpack(endian + "I", data[offset + 4:offset + 8])[0]
            interfaces = []
        else:
            block_type, block_len = struct.unpack(endian + "II", data[offset:offset + 8])
        if block_len < 12 or block_len % 4 or offset + block_len > len(data):
            raise RuntimeError("invalid pcapng block length")
        body = data[offset + 8:offset + block_len - 4]
        if block_type == 0x00000001:  # Interface Description Block
            if len(body) < 8:
                raise RuntimeError("truncated pcapng interface description")
            linktype = struct.unpack(endian + "H", body[:2])[0]
            ts_unit = 1e-6
            opt = 8
            while opt + 4 <= len(body):
                code, opt_len = struct.unpack(endian + "HH", body[opt:opt + 4])
                opt += 4
                if code == 0:
                    break
                if opt + opt_len > len(body):
                    raise RuntimeError("truncated pcapng option")
                if code == 9 and opt_len == 1:  # if_tsresol
                    val = body[opt]
                    ts_unit = 2.0 ** -(val & 0x7f) if val & 0x80 else 10.0 ** -val
                opt += (opt_len + 3) & ~3
            interfaces.append((linktype, ts_unit))
        elif block_type == 0x00000006:  # Enhanced Packet Block
            if len(body) < 20:
                raise RuntimeError("truncated pcapng enhanced packet block")
            iface_id, ts_hi, ts_lo, caplen, origlen = struct.unpack(endian + "IIIII", body[:20])
            if iface_id >= len(interfaces):
                raise RuntimeError(f"pcapng references unknown interface {iface_id}")
            linktype, ts_unit = interfaces[iface_id]
            if linktype != 1:
                raise RuntimeError(f"expected Ethernet pcapng linktype 1, got {linktype}")
            if 20 + caplen > len(body) or caplen > origlen:
                raise RuntimeError("truncated pcapng packet payload")
            ts = ((ts_hi << 32) | ts_lo) * ts_unit
            records.append((ts, body[20:20 + caplen]))
        offset += block_len
    return records


def read_pcap_records(path):
    """Return [(timestamp_seconds, frame_bytes), ...] from classic pcap or pcapng."""
    data = Path(path).read_bytes()
    if len(data) < 24:
        raise RuntimeError(f"pcap file {path} is truncated ({len(data)} bytes)")
    magic = data[:4]
    if magic == b"\x0a\x0d\x0d\x0a":
        return _read_pcapng_records(data)
    if magic == b"\xd4\xc3\xb2\xa1":
        endian, scale = "<", 1e-6
    elif magic == b"\x4d\x3c\xb2\xa1":
        endian, scale = "<", 1e-9
    elif magic == b"\xa1\xb2\xc3\xd4":
        endian, scale = ">", 1e-6
    elif magic == b"\xa1\xb2\x3c\x4d":
        endian, scale = ">", 1e-9
    else:
        raise RuntimeError(f"unexpected pcap magic {magic!r}")
    _, _, _, _, _, linktype = struct.unpack(endian + "HHiiii", data[4:24])
    if linktype != 1:
        raise RuntimeError(f"expected Ethernet pcap linktype 1, got {linktype}")
    records = []
    offset = 24
    while offset < len(data):
        if offset + 16 > len(data):
            raise RuntimeError("truncated pcap packet header")
        ts_sec, ts_sub, incl_len, orig_len = struct.unpack(endian + "IIII", data[offset:offset + 16])
        offset += 16
        if offset + incl_len > len(data) or incl_len > orig_len:
            raise RuntimeError("truncated pcap packet payload")
        records.append((ts_sec + ts_sub * scale, data[offset:offset + incl_len]))
        offset += incl_len
    return records


def read_pcap_frames(path):
    return [frame for _, frame in read_pcap_records(path)]


def parse_pcap_packets(path):
    """Yield (timestamp, kind, info) for Ethernet ARP, IPv4 ICMP Echo and IPv4 UDP frames."""
    for ts, frame in read_pcap_records(path):
        if len(frame) < 14:
            continue
        dst_mac, src_mac, ethertype = struct.unpack("!6s6sH", frame[:14])
        payload = frame[14:]
        if ethertype == 0x0806 and len(payload) >= 28:
            htype, ptype, hlen, plen, op = struct.unpack("!HHBBH", payload[:8])
            if (htype, ptype, hlen, plen) == (1, 0x0800, 6, 4):
                spa, tpa = payload[14:18], payload[24:28]
                yield ts, "arp", (op, src_mac, spa, dst_mac, tpa)
        elif ethertype == 0x0800 and len(payload) >= 20 and payload[0] == 0x45:
            total_len = struct.unpack("!H", payload[2:4])[0]
            if total_len < 20 or total_len > len(payload):
                continue
            proto = payload[9]
            src, dst = payload[12:16], payload[16:20]
            body = payload[20:total_len]
            if proto == 1 and len(body) >= 8 and body[1] == 0:
                yield ts, "icmp", (body[0], src, dst)
            elif proto == 17 and len(body) >= 8:
                sport, dport, ulen = struct.unpack("!HHH", body[:6])
                if ulen == len(body):
                    yield ts, "udp", (src, sport, dst, dport, ulen - 8)


def check_loopback_network(terminal, port=42002):
    """Verify loopback ping and udpcat (empty, 17B, 1472B, oversize, timeout and port rebind)."""
    ping_out = terminal.command(b"ping -c 1 127.0.0.1", b"1 packets transmitted, 1 received")
    if not re.search(rb"bytes from 127\.0\.0\.1: icmp_seq=1 time=\d+\.\d{3} ms\r\n", ping_out):
        raise RuntimeError("loopback ping did not report an ICMP reply with RTT")

    # Ctrl-C must terminate the listener and release the port for immediate rebinding.
    listen = f"udpcat -l 127.0.0.1 {port}".encode()
    start = len(terminal.output)
    terminal.send(listen + b"\r")
    echo = terminal.wait_for(listen + b"\r\n", start)
    terminal.require_blocked(echo)
    terminal.send(b"\x03")
    end = terminal.wait_for(PROMPT, echo, timeout=10)
    interrupted = bytes(terminal.output[echo:end])
    if b"^C\r\n" not in interrupted or b"udpcat:" in interrupted:
        raise RuntimeError(f"Ctrl-C failed to interrupt loopback udpcat cleanly: {interrupted!r}")

    # Rebind the same port and verify receive timeout releases it too.
    started = time.monotonic()
    terminal.command(f"udpcat -l -W 1 127.0.0.1 {port}".encode(), b"udpcat: receive timed out")
    if time.monotonic() - started < 0.85:
        raise RuntimeError("loopback udpcat timed out before its one-second wait")

    # Exercise 0, 17 and 1472 bytes across repeated rebinds of the same port.
    for size in UDPCAT_LENGTHS:
        payload = tty_udp_payload(size)
        path = f"/tmp/udp-lo-{size}".encode()
        cmd = (
            f"cat | udpcat 127.0.0.1 {port} | udpcat -l -W 3 127.0.0.1 {port} | tee ".encode()
            + path
            + b" | cksum"
        )
        start = len(terminal.output)
        terminal.send(cmd + b"\r")
        cursor = terminal.wait_for(cmd + b"\r\n", start)
        terminal.require_blocked(cursor)
        sent_at = time.monotonic()
        for line in payload.splitlines():
            terminal.send(line + b"\r")
            cursor = terminal.wait_for(line + b"\r\n", cursor)
        terminal.send(b"\x04")
        end = terminal.wait_for(PROMPT, cursor, timeout=15)
        transcript = bytes(terminal.output[start:end])
        if b"udpcat:" in transcript:
            raise RuntimeError(f"loopback udpcat {size}B reported an error: {transcript!r}")
        if size == 0 and time.monotonic() - sent_at >= 2.0:
            raise RuntimeError("loopback empty UDP datagram did not wake the listener before timeout")
        expected_sum = checksum(payload)
        if b"\r\n" + expected_sum + b"\r\n" not in transcript:
            raise RuntimeError(f"loopback udpcat {size}B cksum mismatch (expected {expected_sum!r})")

        cat_cmd = b"cat " + path
        start = len(terminal.output)
        terminal.send(cat_cmd + b"\r")
        body_start = terminal.wait_for(cat_cmd + b"\r\n", start)
        body_end = terminal.wait_for(PROMPT, body_start, timeout=15) - len(PROMPT)
        compare_bytes(
            bytes(terminal.output[body_start:body_end]),
            payload.replace(b"\n", b"\r\n"),
            f"loopback udpcat {size}B",
        )
        terminal.command(b"cksum " + path, expected_sum + b" " + path)

    terminal.command(b"cp /tmp/udp-lo-1472 /tmp/udp-lo-oversize")
    terminal.command(b"echo >> /tmp/udp-lo-oversize")
    terminal.command(
        f"udpcat 127.0.0.1 {port} < /tmp/udp-lo-oversize".encode(),
        b"udpcat: input exceeds 1472 bytes",
    )
    bad = terminal.command(f"udpcat -l -W 0 127.0.0.1 {port}".encode())
    if b"usage: udpcat" not in bad:
        raise RuntimeError("loopback udpcat did not reject -W 0")
    terminal.command(b"rm /tmp/udp-lo-0 /tmp/udp-lo-17 /tmp/udp-lo-1472 /tmp/udp-lo-oversize")
