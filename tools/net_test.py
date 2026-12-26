"""Mac acceptance harness for real-hardware Minux v4.9 IPv4, ARP, ICMP and UDP."""

import argparse
from contextlib import contextmanager
from datetime import datetime
import ipaddress
import os
from pathlib import Path
import re
import select
import signal
import socket
import subprocess
import sys
import termios
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))

from net_common import (  # noqa: E402
    PROMPT, UDPCAT_LENGTHS, check_loopback_network, checksum,
    parse_pcap_packets, receive_udp, udpcat_payload,
)


def parse_mac(value):
    if not re.fullmatch(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", value):
        raise argparse.ArgumentTypeError(f"invalid MAC address: {value}")
    raw = bytes.fromhex(value.replace(":", ""))
    if raw[0] & 1 or raw == bytes(6):
        raise argparse.ArgumentTypeError(f"expected a unicast MAC address: {value}")
    return value.lower()


class SerialPort:
    """Raw 8N1 COM1 serial client with incremental raw log persistence."""

    def __init__(self, device, baud, log_path, verbose=False):
        self.device = device
        self.baud = baud
        self.log_path = log_path
        self.verbose = verbose
        self.output = bytearray()
        self.fd = -1
        self.log_file = None

    def __enter__(self):
        speed = getattr(termios, f"B{self.baud}", None)
        if speed is None:
            raise RuntimeError(f"unsupported serial baud rate: {self.baud}")
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        self.log_file = self.log_path.open("wb")
        self.fd = os.open(self.device, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attrs = termios.tcgetattr(self.fd)
            attrs[0] = 0  # iflag: raw, disable XON/XOFF and CR/NL translation
            attrs[1] = 0  # oflag: raw
            attrs[2] = (
                (attrs[2] & ~(termios.CSIZE | termios.PARENB | termios.CSTOPB | termios.CRTSCTS))
                | termios.CS8 | termios.CLOCAL | termios.CREAD
            )
            attrs[3] = 0  # lflag: raw, no echo/canonical/signals
            attrs[4] = speed
            attrs[5] = speed
            attrs[6][termios.VMIN] = 1
            attrs[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
            termios.tcflush(self.fd, termios.TCIOFLUSH)
        except BaseException:
            os.close(self.fd)
            self.fd = -1
            self.log_file.close()
            self.log_file = None
            raise
        return self

    def __exit__(self, *exc):
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1
        if self.log_file is not None:
            self.log_file.flush()
            self.log_file.close()
            self.log_file = None

    def read(self, timeout):
        if not select.select([self.fd], [], [], max(0.0, timeout))[0]:
            return b""
        try:
            chunk = os.read(self.fd, 4096)
        except BlockingIOError:
            return b""
        if not chunk:
            raise RuntimeError(f"serial device {self.device} closed unexpectedly")
        self.output.extend(chunk)
        self.log_file.write(chunk)
        self.log_file.flush()
        if self.verbose:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        if re.search(rb"Kernel panic - not syncing:[^\n]*\n", self.output):
            raise RuntimeError("Minux kernel panic on COM1")
        return chunk

    def send(self, data):
        view = memoryview(data)
        sent = 0
        while sent < len(view):
            if not select.select([], [self.fd], [], 5.0)[1]:
                raise RuntimeError(f"timed out writing to {self.device}")
            try:
                n = os.write(self.fd, view[sent:])
            except BlockingIOError:
                continue
            if n <= 0:
                raise RuntimeError(f"serial write failed on {self.device}")
            sent += n

    def wait_for(self, marker, start=0, timeout=30, count=1):
        deadline = time.monotonic() + timeout
        while self.output[start:].count(marker) < count:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RuntimeError(f"timed out waiting for {marker!r}")
            self.read(min(remaining, 0.25))
        end = self.output.find(marker, start) + len(marker)
        for _ in range(count - 1):
            end = self.output.find(marker, end) + len(marker)
        return end

    def require_blocked(self, start, duration=0.25):
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            self.read(max(0.0, deadline - time.monotonic()))
            if PROMPT in self.output[start:]:
                raise RuntimeError("shell returned to its prompt before the foreground command finished")

    def command(self, command, expected=None, timeout=15):
        start = len(self.output)
        self.send(command + b"\r")
        end = self.wait_for(PROMPT, start, timeout=timeout)
        reply = bytes(self.output[start:end])
        if expected is not None and b"\r\n" + expected + b"\r\n" not in reply:
            raise RuntimeError(f"{command!r}: missing output line {expected!r}")
        return reply


@contextmanager
def capture_pcap(interface, path, bpf_filter):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        raise RuntimeError(f"PCAP already exists: {path}")
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    command = [
        "tcpdump", "-i", interface, "-p", "-n", "-Q", "inout",
        "--immediate-mode", "-s", "0", "-U", "-w", str(path), bpf_filter,
    ]
    # macOS administrator launchers can block SIGINT. tcpdump inherits the
    # spawning thread's mask and needs SIGINT to flush the capture and exit.
    old_mask = signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGINT})
    try:
        proc = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)

    startup = bytearray()
    try:
        deadline = time.monotonic() + 5
        while b"listening on " not in startup:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([proc.stderr], [], [], left)[0]:
                raise RuntimeError("tcpdump did not start capturing")
            chunk = os.read(proc.stderr.fileno(), 4096)
            if not chunk:
                raise RuntimeError("tcpdump exited during startup")
            startup.extend(chunk)
        print(startup.decode(errors="replace").strip(), flush=True)
        startup.clear()
        yield
        time.sleep(0.2)
    finally:
        running = proc.poll() is None
        if running:
            proc.send_signal(signal.SIGINT)
        timed_out = False
        try:
            _, stderr = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            timed_out = True
            proc.kill()
            _, stderr = proc.communicate()
        output = (startup + stderr).decode(errors="replace").strip()
        if output:
            print(output, flush=True)
    if timed_out:
        raise RuntimeError("tcpdump did not exit within 5 seconds of SIGINT; sent SIGKILL")
    if not running or proc.returncode:
        raise RuntimeError(f"tcpdump failed (exit {proc.returncode})")
    if not path.is_file() or path.stat().st_size <= 24:
        raise RuntimeError(f"tcpdump saved no packets in {path}")


class MacInterface:
    """Manage the temporary Mac peer IPv4 address on a direct-link Ethernet port."""

    def __init__(self, interface, peer_ip, netmask, guest_ip, keep_ip=False):
        self.interface = interface
        self.peer_ip = peer_ip
        self.netmask = netmask
        self.guest_ip = guest_ip
        self.keep_ip = keep_ip
        self.had_ip = False

    def _ifconfig(self, *args, check=True):
        return subprocess.run(
            ["/sbin/ifconfig", self.interface, *args],
            capture_output=True, text=True, check=check,
        )

    def has_ip(self):
        out = self._ifconfig().stdout
        return re.search(rf"^\s*inet\s+{re.escape(self.peer_ip)}\b", out, re.MULTILINE) is not None

    def is_active(self):
        return "status: active" in self._ifconfig().stdout

    def remove_ip(self):
        if self.has_ip():
            self._ifconfig("inet", self.peer_ip, "delete")

    def clear_arp(self):
        subprocess.run(["/usr/sbin/arp", "-n", "-d", self.guest_ip],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)

    def configure_ip(self):
        if not self.has_ip():
            self._ifconfig("alias", self.peer_ip, "netmask", self.netmask, "up")
        deadline = time.monotonic() + 5
        while not self.has_ip():
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{self.interface} did not acquire {self.peer_ip}")
            time.sleep(0.05)
        self.clear_arp()

    def wait_active(self, timeout=15):
        deadline = time.monotonic() + timeout
        while not self.is_active():
            if time.monotonic() >= deadline:
                raise RuntimeError(f"Mac interface {self.interface} did not report active link")
            time.sleep(0.1)

    def __enter__(self):
        self.had_ip = self.has_ip()
        self.remove_ip()
        self._ifconfig("up")
        self.clear_arp()
        return self

    def __exit__(self, *exc):
        if self.had_ip:
            self._ifconfig("alias", self.peer_ip, "netmask", self.netmask, "up", check=False)
        elif not self.keep_ip and self.has_ip():
            self._ifconfig("inet", self.peer_ip, "delete", check=False)


class AcceptanceReport:
    def __init__(self, args, log_dir, serial_path, pcap_path):
        self.args = args
        self.log_dir = log_dir
        self.serial_path = serial_path
        self.pcap_path = pcap_path
        self.results = []

    def run_step(self, name, func):
        print(f"[ RUN      ] {name}", flush=True)
        try:
            detail = func() or "ok"
        except BaseException as exc:
            self.results.append((name, "FAIL", str(exc)))
            print(f"[  FAILED  ] {name}: {exc}", flush=True)
            raise
        self.results.append((name, "PASS", detail))
        print(f"[       OK ] {name} ({detail})", flush=True)
        return detail

    def write(self, serial_bytes):
        report_path = self.log_dir / "report.txt"
        lines = [
            f"Minux v4.9 real-hardware network acceptance ({datetime.now().isoformat(timespec='seconds')})",
            f"serial={self.args.serial} baud={self.args.baud} interface={self.args.interface}",
            f"guest={self.args.guest_ip}/{self.args.prefix} gateway={self.args.gateway} peer={self.args.peer_ip}",
            f"serial_log={self.serial_path}",
            f"pcap={self.pcap_path}",
            "",
            "== Checks ==",
        ]
        for name, status, detail in self.results:
            lines.append(f"[{status}] {name}: {detail}")
        text = serial_bytes.decode("utf-8", errors="replace").replace("\r\n", "\n")
        driver_lines = [line for line in text.splitlines()
                        if line.startswith(("igc:", "IPv4:", "hwinfo: cmdline="))]
        if driver_lines:
            lines.extend(["", "== Serial Network Log =="])
            lines.extend(driver_lines)
        report_path.write_text("\n".join(lines) + "\n")
        return report_path


def run_mac_ping(interface, peer_ip, guest_ip, count=2):
    result = subprocess.run(
        ["/sbin/ping", "-n", "-c", str(count), "-i", "0.2", "-W", "2000", "-t", "6",
         "-b", interface, "-S", peer_ip, guest_ip],
        capture_output=True, text=True, check=False,
    )
    if result.returncode != 0 or f"{count} packets received" not in result.stdout:
        raise RuntimeError(
            f"Mac ping {peer_ip} -> {guest_ip} failed (rc={result.returncode}): "
            f"{result.stdout.strip()} {result.stderr.strip()}"
        )


def run_bidirectional_exchange(terminal, interface, peer_ip, guest_ip, guest_port, phase):
    # 1. Minux -> Mac ping
    reply = terminal.command(
        f"ping -c 2 -W 2 {peer_ip}".encode(),
        b"2 packets transmitted, 2 received",
        timeout=15,
    )
    if not re.search(rf"bytes from {re.escape(peer_ip)}: icmp_seq=2 time=\d+\.\d{{3}} ms\r\n".encode(), reply):
        raise RuntimeError(f"{phase}: Minux ping output missing RTT for seq=2")

    # 2. Mac -> Minux ping
    run_mac_ping(interface, peer_ip, guest_ip, count=2)

    # 3. Mac -> Minux (/tmp) -> Mac UDP for 0, 17 and 1472 bytes
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as listener:
        sender.bind((peer_ip, 0))
        listener.bind((peer_ip, 0))
        listener_port = listener.getsockname()[1]

        for size in UDPCAT_LENGTHS:
            payload = udpcat_payload(size)
            path = f"/tmp/udp-{phase}-{size}".encode()
            recv_cmd = (
                f"udpcat -l -W 5 {guest_ip} {guest_port} | tee ".encode()
                + path
                + b" | cksum"
            )
            start = len(terminal.output)
            terminal.send(recv_cmd + b"\r")
            echo = terminal.wait_for(recv_cmd + b"\r\n", start)
            terminal.require_blocked(echo)
            sent_at = time.monotonic()
            sender.sendto(payload, (guest_ip, guest_port))
            end = terminal.wait_for(PROMPT, echo, timeout=15)
            transcript = bytes(terminal.output[start:end])
            if b"udpcat:" in transcript:
                raise RuntimeError(f"{phase} Mac->Minux UDP {size}B failed: {transcript!r}")
            if size == 0 and time.monotonic() - sent_at >= 3.0:
                raise RuntimeError(f"{phase} Mac->Minux empty UDP datagram timed out instead of receiving 0B")
            expected_sum = checksum(payload)
            if b"\r\n" + expected_sum + b"\r\n" not in transcript:
                raise RuntimeError(f"{phase} Mac->Minux UDP {size}B cksum mismatch (expected {expected_sum!r})")

            send_cmd = f"udpcat {peer_ip} {listener_port} < ".encode() + path
            send_start = len(terminal.output)
            terminal.send(send_cmd + b"\r")
            peer = receive_udp(listener, payload, f"{phase} Minux->Mac UDP {size}B", time.monotonic() + 10.0)
            if peer[0] != guest_ip:
                raise RuntimeError(f"{phase} Minux->Mac UDP {size}B came from unexpected peer {peer!r}")
            send_end = terminal.wait_for(PROMPT, send_start, timeout=15)
            if b"udpcat:" in terminal.output[send_start:send_end]:
                raise RuntimeError(f"{phase} Minux->Mac UDP {size}B reported an error on COM1")

        if phase == "pre":
            terminal.command(b"cp /tmp/udp-pre-1472 /tmp/udp-pre-oversize")
            terminal.command(b"echo >> /tmp/udp-pre-oversize")
            terminal.command(
                f"udpcat {peer_ip} {listener_port} < /tmp/udp-pre-oversize".encode(),
                b"udpcat: input exceeds 1472 bytes",
            )
            if select.select([listener], [], [], 0.1)[0]:
                raise RuntimeError("udpcat transmitted an oversized datagram")

        return listener_port


def verify_real_pcap(path, guest_ip, peer_ip, guest_port, pre_listener_port, post_listener_port,
                     t_arp_start, t_peer_online, t_link_down, t_recovered):
    guest_bytes = socket.inet_aton(guest_ip)
    peer_bytes = socket.inet_aton(peer_ip)

    arp_reqs = []
    arp_replies = []
    pre_icmp = set()
    post_icmp = set()
    pre_udp_in, pre_udp_out = set(), set()
    post_udp_in, post_udp_out = set(), set()

    for ts, kind, info in parse_pcap_packets(path):
        if kind == "arp":
            op, _, spa, _, tpa = info
            if op == 1 and spa == guest_bytes and tpa == peer_bytes:
                arp_reqs.append(ts)
            elif op == 2 and spa == peer_bytes and tpa == guest_bytes:
                arp_replies.append(ts)
        elif kind == "icmp":
            icmp_type, src, dst = info
            tag = (icmp_type, src, dst)
            if t_peer_online - 0.5 <= ts <= t_link_down + 0.5:
                pre_icmp.add(tag)
            elif ts >= t_recovered - 0.5:
                post_icmp.add(tag)
        elif kind == "udp":
            src, _, dst, dport, data_len = info
            if t_peer_online - 0.5 <= ts <= t_link_down + 0.5:
                if src == peer_bytes and dst == guest_bytes and dport == guest_port:
                    pre_udp_in.add(data_len)
                elif src == guest_bytes and dst == peer_bytes and dport == pre_listener_port:
                    pre_udp_out.add(data_len)
            elif ts >= t_recovered - 0.5:
                if src == peer_bytes and dst == guest_bytes and dport == guest_port:
                    post_udp_in.add(data_len)
                elif src == guest_bytes and dst == peer_bytes and dport == post_listener_port:
                    post_udp_out.add(data_len)

    # Phase 2 ARP timeout and re-resolution checks.
    early_reqs = [ts for ts in arp_reqs if t_arp_start - 1.0 <= ts < t_peer_online]
    early_replies = [ts for ts in arp_replies if ts < t_peer_online]
    late_reqs = [ts for ts in arp_reqs if ts >= t_peer_online - 0.1]
    late_replies = [ts for ts in arp_replies if ts >= t_peer_online - 0.1]
    if not early_reqs:
        raise RuntimeError("pcap missing initial ARP Request during timeout phase")
    if early_replies:
        raise RuntimeError("pcap saw unexpected ARP Reply before peer IP came online")
    if not late_reqs or not late_replies:
        raise RuntimeError("pcap missing re-resolved ARP Request/Reply after peer came online")
    if max(late_reqs) - min(early_reqs) < 1.0:
        raise RuntimeError("pcap gap between initial and re-resolved ARP Requests is under 1 second")

    expected_icmp = {
        (8, guest_bytes, peer_bytes), (0, peer_bytes, guest_bytes),
        (8, peer_bytes, guest_bytes), (0, guest_bytes, peer_bytes),
    }
    expected_udp = set(UDPCAT_LENGTHS)
    if not expected_icmp.issubset(pre_icmp):
        raise RuntimeError(f"pcap missing pre-unplug bidirectional ICMP: got {len(pre_icmp)}/4 directions")
    if not expected_icmp.issubset(post_icmp):
        raise RuntimeError(f"pcap missing post-replug bidirectional ICMP: got {len(post_icmp)}/4 directions")
    if pre_udp_in != expected_udp or pre_udp_out != expected_udp:
        raise RuntimeError(f"pcap pre-unplug UDP sizes mismatch: in={sorted(pre_udp_in)} out={sorted(pre_udp_out)}")
    if post_udp_in != expected_udp or post_udp_out != expected_udp:
        raise RuntimeError(f"pcap post-replug UDP sizes mismatch: in={sorted(post_udp_in)} out={sorted(post_udp_out)}")

    return (
        f"ARP reqs={len(arp_reqs)} replies={len(arp_replies)}, "
        f"ICMP pre/post=both-ways, UDP pre/post={sorted(expected_udp)}"
    )


def run_acceptance(args):
    iface_net = ipaddress.IPv4Interface(f"{args.guest_ip}/{args.prefix}")
    peer_addr = ipaddress.IPv4Address(args.peer_ip)
    if peer_addr not in iface_net.network or peer_addr == iface_net.ip:
        raise RuntimeError(f"peer {args.peer_ip} must be a distinct host in {iface_net.network}")
    netmask = str(iface_net.netmask)

    stamp = f"{datetime.now():%Y%m%d-%H%M%S}-{os.getpid()}"
    log_dir = args.log_dir or (Path("build-x86_64/test-logs/g31xc-n100") / f"net-{stamp}")
    log_dir.mkdir(parents=True, exist_ok=True)
    serial_path = log_dir / "serial.log"
    pcap_path = log_dir / "eth0.pcap"
    bpf_filter = f"arp or (ip and (host {args.guest_ip} or host {args.peer_ip}))"
    report = AcceptanceReport(args, log_dir, serial_path, pcap_path)

    serial_bytes = b""
    mac_iface = MacInterface(args.interface, args.peer_ip, netmask, args.guest_ip, keep_ip=args.keep_ip)
    try:
        with mac_iface, capture_pcap(args.interface, pcap_path, bpf_filter), \
             SerialPort(args.serial, args.baud, serial_path, verbose=args.verbose) as terminal:
            try:
                print(
                    f"Minux v4.9 acceptance started (logs: {log_dir})\n"
                    f"Expected U-disk MINUX.CFG: minux.ip={args.guest_ip}/{args.prefix}"
                    + ("" if args.gateway == "none" else f",{args.gateway}")
                    + f"\nBoot the industrial PC now; waiting up to {args.boot_timeout}s for COM1 prompt...",
                    flush=True,
                )

                # Step 1: Wait for boot, verify eth0/MAC/IPv4/link, then run loopback ping & udpcat.
                def step_boot_and_loopback():
                    terminal.wait_for(PROMPT, timeout=args.boot_timeout)
                    boot_text = terminal.output.decode("utf-8", errors="replace").replace("\r\n", "\n")
                    mac_match = re.search(r"^igc: eth0 MAC=([0-9a-f]{2}(?::[0-9a-f]{2}){5})$",
                                          boot_text, re.M)
                    if not mac_match:
                        raise RuntimeError("missing 'igc: eth0 MAC=...' in boot serial log")
                    mac = mac_match.group(1)
                    if args.target_mac and mac != args.target_mac:
                        raise RuntimeError(f"eth0 MAC {mac} != expected {args.target_mac}")
                    expected_ip = (
                        f"IPv4: eth0 address={args.guest_ip} netmask={netmask} gateway={args.gateway}"
                    )
                    if expected_ip not in boot_text:
                        raise RuntimeError(f"missing {expected_ip!r} in boot serial log")
                    poll_match = re.search(r"^igc: eth0 polling started, link=(up|down)$",
                                           boot_text, re.M)
                    if not poll_match:
                        raise RuntimeError("missing 'igc: eth0 polling started' in boot serial log")
                    link = poll_match.group(1)
                    if link == "down":
                        print(">>> eth0 link is down at boot; ensure Ethernet cable is plugged in (60s)...",
                              flush=True)
                        pos = len(terminal.output)
                        up_end = terminal.wait_for(b"igc: eth0 link=up", start=pos, timeout=60)
                        terminal.wait_for(b"\r\n", start=up_end, timeout=5)
                        terminal.command(b"echo link-ready", b"link-ready")
                        link = "up (negotiated after boot)"
                    mac_iface.wait_active(timeout=15)
                    check_loopback_network(terminal, port=args.loop_port)
                    return f"eth0 MAC={mac} {args.guest_ip}/{args.prefix} link={link}"

                report.run_step("1. Boot, loopback (ping & udpcat 0/17/1472B) and eth0 identity",
                                step_boot_and_loopback)

                # Step 2: ARP timeout before peer IP is configured, then bring peer online and re-resolve.
                t_arp_start = 0.0
                t_peer_online = 0.0

                def step_arp_timeout_and_online():
                    nonlocal t_arp_start, t_peer_online
                    if mac_iface.has_ip():
                        raise RuntimeError(f"{args.interface} unexpectedly still has {args.peer_ip}")
                    t_arp_start = time.time()
                    started = time.monotonic()
                    out = terminal.command(
                        f"ping -c 1 -W 2 {args.peer_ip}".encode(),
                        b"1 packets transmitted, 0 received",
                        timeout=15,
                    )
                    if b"Request timeout for icmp_seq=1\r\n" not in out or time.monotonic() - started < 1.5:
                        raise RuntimeError("initial ping did not observe ARP timeout (>1s)")

                    t_peer_online = time.time()
                    mac_iface.configure_ip()
                    mac_iface.wait_active(timeout=10)
                    terminal.command(
                        f"ping -c 2 -W 2 {args.peer_ip}".encode(),
                        b"2 packets transmitted, 2 received",
                        timeout=15,
                    )
                    return f"timed out without {args.peer_ip}, re-resolved after online"

                report.run_step("2. ARP timeout (>1s) then peer online and re-resolution",
                                step_arp_timeout_and_online)

                # Step 3: Bidirectional ping and UDP (0, 17, 1472B) + oversize check.
                pre_listener_port = 0

                def step_pre_bidirectional():
                    nonlocal pre_listener_port
                    pre_listener_port = run_bidirectional_exchange(
                        terminal, args.interface, args.peer_ip, args.guest_ip, args.guest_port, "pre",
                    )
                    return f"ICMP both ways, UDP 0/17/1472B both ways + oversize rejected (mac port {pre_listener_port})"

                report.run_step("3. Bidirectional ping and UDP (0/17/1472B) before unplug",
                                step_pre_bidirectional)

                # Step 4: Unplug and replug cable once, verify link down/up and re-test ICMP & UDP.
                t_link_down = 0.0
                t_recovered = 0.0
                post_listener_port = 0

                def step_link_flap_and_recover():
                    nonlocal t_link_down, t_recovered, post_listener_port
                    pos = len(terminal.output)
                    print(
                        "\n>>> UNPLUG the Ethernet cable from the industrial PC now "
                        "(keep the Mac USB Ethernet adapter connected). Waiting for link=down (60s)...",
                        flush=True,
                    )
                    down_end = terminal.wait_for(b"igc: eth0 link=down", start=pos, timeout=60)
                    down_line_end = terminal.wait_for(b"\r\n", start=down_end, timeout=5)
                    t_link_down = time.time()
                    down_line = terminal.output[down_end - len(b"igc: eth0 link=down"):down_line_end].decode(
                        errors="replace"
                    ).strip()
                    print(f"    {down_line}", flush=True)

                    pos = down_line_end
                    print(
                        ">>> Link down confirmed. RECONNECT the Ethernet cable now. "
                        "Waiting for link=up (90s)...",
                        flush=True,
                    )
                    up_end = terminal.wait_for(b"igc: eth0 link=up", start=pos, timeout=90)
                    up_line_end = terminal.wait_for(b"\r\n", start=up_end, timeout=5)
                    up_line = terminal.output[up_end - len(b"igc: eth0 link=up"):up_line_end].decode(
                        errors="replace"
                    ).strip()
                    print(f"    {up_line}", flush=True)

                    mac_iface.wait_active(timeout=15)
                    mac_iface.configure_ip()
                    t_recovered = time.time()
                    terminal.command(b"echo link-recovered", b"link-recovered")

                    post_listener_port = run_bidirectional_exchange(
                        terminal, args.interface, args.peer_ip, args.guest_ip, args.guest_port, "post",
                    )
                    return f"link down/up logged, ICMP & UDP 0/17/1472B recovered (mac port {post_listener_port})"

                report.run_step("4. Physical link unplug/replug recovery and re-test",
                                step_link_flap_and_recover)

                if not args.no_poweroff:
                    def step_poweroff():
                        pos = len(terminal.output)
                        terminal.send(b"poweroff\r")
                        off = terminal.wait_for(b"Minux: power off\r\n", start=pos, timeout=15)
                        stats_end = terminal.wait_for(b"igc: eth0 link=", start=off, timeout=5)
                        line_end = terminal.wait_for(b"\r\n", start=stats_end, timeout=5)
                        return terminal.output[stats_end - len(b"igc: eth0 link="):line_end].decode(
                            errors="replace"
                        ).strip()

                    report.run_step("5. Clean poweroff and final eth0 counters", step_poweroff)
            finally:
                serial_bytes = bytes(terminal.output)

        # tcpdump has now closed and flushed eth0.pcap; verify ARP/ICMP/UDP capture.
        report.run_step(
            "6. PCAP verification (ARP timeout/re-resolve, pre/post ICMP & UDP)",
            lambda: verify_real_pcap(
                pcap_path, args.guest_ip, args.peer_ip, args.guest_port,
                pre_listener_port, post_listener_port,
                t_arp_start, t_peer_online, t_link_down, t_recovered,
            ),
        )
    finally:
        report_path = report.write(serial_bytes)
        print(f"Artifacts saved: serial={serial_path} pcap={pcap_path} report={report_path}", flush=True)

    print("Mac v4.9 real-hardware network acceptance passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True, help="Mac COM1 serial device, e.g. /dev/cu.usbserial-10")
    parser.add_argument("--interface", required=True, help="Mac Ethernet interface, e.g. en5")
    parser.add_argument("--target-mac", type=parse_mac, help="expected Minux eth0 MAC address")
    parser.add_argument("--guest-ip", default="192.168.77.2", help="Minux eth0 IPv4 address (default: 192.168.77.2)")
    parser.add_argument("--peer-ip", default="192.168.77.1", help="Mac IPv4 address (default: 192.168.77.1)")
    parser.add_argument("--prefix", type=int, default=24, help="IPv4 subnet prefix length (default: 24)")
    parser.add_argument("--gateway", default="none", help="expected Minux gateway in boot log (default: none)")
    parser.add_argument("--guest-port", type=int, default=42001, help="Minux UDP receive port (default: 42001)")
    parser.add_argument("--loop-port", type=int, default=42002, help="Minux loopback UDP port (default: 42002)")
    parser.add_argument("--baud", type=int, default=115200, help="COM1 baud rate (default: 115200)")
    parser.add_argument("--boot-timeout", type=int, default=180, help="seconds to wait for Minux shell prompt")
    parser.add_argument("--log-dir", type=Path, help="output directory for serial.log, eth0.pcap and report.txt")
    parser.add_argument("--keep-ip", action="store_true", help="keep the peer IP configured on exit")
    parser.add_argument("--no-poweroff", action="store_true", help="leave Minux running instead of sending poweroff")
    parser.add_argument("--verbose", action="store_true", help="echo raw COM1 serial output to stdout")
    args = parser.parse_args()
    if not 0 <= args.prefix <= 32:
        parser.error("--prefix must be between 0 and 32")
    if args.boot_timeout <= 0:
        parser.error("--boot-timeout must be positive")
    try:
        run_acceptance(args)
    except KeyboardInterrupt:
        print("[  FAILED  ] acceptance interrupted", file=sys.stderr, flush=True)
        return 130
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        print(f"[  FAILED  ] acceptance failed: {exc}", file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
