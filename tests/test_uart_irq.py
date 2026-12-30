"""Verify kernel selftests, the /init process lifecycle and UART reception in QEMU."""

import argparse
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import time

from mktestfs import probe_pattern


TYPED = b"IRQ-onxy"
EDITED_LINE = b"IRQ-one\r\n"
PROMPT = b"minux$ "
TIMEOUT = 20
SECTOR_SIZE = 512
FIXTURE_SECTORS = 32
WRITE_SECTOR = 29
WRITE_COUNT = 2
NET_MAC = bytes.fromhex("52 54 00 12 34 56")
NET_PEER_MAC = bytes.fromhex("02 00 00 00 00 01")
NET_GATEWAY_MAC = bytes.fromhex("02 00 00 00 00 02")
GUEST_IP = bytes((10, 0, 2, 15))
PEER_IP = bytes((10, 0, 2, 99))
GATEWAY_IP = bytes((10, 0, 2, 2))
OFFLINK_IP = bytes((203, 0, 113, 7))


def fixture_sector(sector):
    head = sector.to_bytes(8, "little")
    tail = bytes((sector * 37 + i * 7 + i // 256) & 255 for i in range(8, SECTOR_SIZE))
    return head + tail


def written_sector(sector):
    head = (sector ^ 0x6d696e7578777232).to_bytes(8, "little")
    tail = bytes(((sector * 53 + i * 19 + i // 128) ^ 0xa5) & 255 for i in range(8, SECTOR_SIZE))
    return head + tail


def host_cksum(data):
    result = subprocess.run(["cksum"], input=data, capture_output=True, timeout=TIMEOUT)
    if result.returncode:
        raise RuntimeError(f"host cksum exited with status {result.returncode}: {result.stderr!r}")
    fields = result.stdout.split()
    if len(fields) != 2 or not all(field.isdigit() for field in fields) or int(fields[1]) != len(data):
        raise RuntimeError(f"unexpected host cksum output: {result.stdout!r}")
    return b" ".join(fields)


def check_disk_persistence(origin_path, image_path):
    origin = origin_path.read_bytes()
    actual = image_path.read_bytes()
    expected_size = FIXTURE_SECTORS * SECTOR_SIZE
    if len(origin) != expected_size or len(actual) != expected_size:
        raise RuntimeError(f"unexpected disk image size {len(actual)} (expected {expected_size})")
    for sector in range(FIXTURE_SECTORS):
        start = sector * SECTOR_SIZE
        got = actual[start:start + SECTOR_SIZE]
        if WRITE_SECTOR <= sector < WRITE_SECTOR + WRITE_COUNT:
            if got != written_sector(sector):
                raise RuntimeError(f"host readback mismatch in written fixture sector {sector}")
        elif got != fixture_sector(sector):
            raise RuntimeError(f"unwritten fixture sector {sector} changed on host")


def check_disk_reboot(qemu):
    # Reopen the same image in a fresh VM before any write tests can run again.
    result = subprocess.run(qemu + ["-append", "minux.test=block-readback"],
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=TIMEOUT)
    if result.returncode or b"[       OK ] block readback (" not in result.stdout:
        tail = result.stdout[-2048:].decode(errors="replace")
        raise RuntimeError(f"disk readback after reboot failed:\n{tail}")
    print("[       OK ] disk readback after independent QEMU boot")


def check_boot_reservations(output):
    def ranges(label):
        pattern = rb"(?m)^" + re.escape(label) + rb": \[(0x[0-9a-f]+), (0x[0-9a-f]+)\)"
        return [(int(lo, 16), int(hi, 16)) for lo, hi in re.findall(pattern, output)]

    reserved = ranges(b"pre-buddy reserved")
    kernel = ranges(b"kernel image")
    dtb = ranges(b"DTB storage")
    firmware = ranges(b"FDT reserved-memory") + ranges(b"FDT reserved")
    if len(kernel) != 1 or len(dtb) != 1 or not firmware:
        raise RuntimeError("missing kernel, DTB or firmware boot ranges")
    for start, end in kernel + dtb + firmware:
        if not any(lo <= start < end <= hi for lo, hi in reserved):
            raise RuntimeError(f"boot range [{start:#x}, {end:#x}) missing before buddy")


def send_net_frames(net, frames):
    # QEMU 的 stream socket 网络后端在每帧前加四字节大端长度。
    net.sendall(b"".join(len(frame).to_bytes(4, "big") + frame for frame in frames))


def read_net_frame(reply):
    prefix = reply.read(4)
    length = int.from_bytes(prefix, "big")
    if len(prefix) != 4 or not 14 <= length <= 1514:
        raise RuntimeError(f"unexpected QEMU Ethernet frame length: {prefix!r}")
    frame = reply.read(length)
    if len(frame) != length:
        raise RuntimeError("truncated QEMU Ethernet frame")
    return frame


def exchange_net_frames(net, reply, deadline):
    for start in range(0, 64, 8):
        frames = []
        for seq in range(start, start + 8):
            length = 1514 if seq % 2 else 60
            payload = bytes((seq + i * 17) & 255 for i in range(length - 14))
            frames.append(NET_MAC + NET_PEER_MAC + b"\x88\xb5" + payload)
        net.settimeout(max(0.01, min(3, deadline - time.monotonic())))
        send_net_frames(net, frames)
        for seq, frame in enumerate(frames, start):
            if read_net_frame(reply) != frame[6:12] + frame[:6] + frame[12:]:
                raise RuntimeError(f"frame {seq} differs from the sent Ethernet frame")


def arp_frame(sender_mac, sender_ip, target_mac, target_ip):
    dest = target_mac or b"\xff" * 6
    op = 2 if target_mac else 1
    body = struct.pack("!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, op, sender_mac, sender_ip,
                       target_mac or bytes(6), target_ip)
    return (dest + sender_mac + b"\x08\x06" + body).ljust(60, b"\0")


def internet_checksum(data):
    if len(data) % 2:
        data += b"\0"
    value = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while value >> 16:
        value = (value & 0xffff) + (value >> 16)
    return (~value) & 0xffff


def echo_request(peer_ip, identifier, *, bad_ip=False, bad_icmp=False, truncated=False):
    icmp = struct.pack("!BBHHH", 8, 0, 0, identifier, 1) + b"\x00echo"
    checksum = internet_checksum(icmp) ^ bad_icmp
    icmp = icmp[:2] + struct.pack("!H", checksum) + icmp[4:]
    length = 200 if truncated else 20 + len(icmp)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, length, 0, 0x4000, 64, 1, 0, peer_ip, GUEST_IP)
    checksum = internet_checksum(ip) ^ bad_ip
    ip = ip[:10] + struct.pack("!H", checksum) + ip[12:]
    return (NET_MAC + NET_PEER_MAC + b"\x08\x00" + ip + icmp).ljust(60, b"\0")


def exchange_arp(net, reply):
    if read_net_frame(reply) != arp_frame(NET_MAC, GUEST_IP, None, PEER_IP):
        raise RuntimeError("expected a broadcast ARP request for the on-link destination")
    probe_ip = bytes((10, 0, 2, 98))
    send_net_frames(net, [arp_frame(NET_PEER_MAC, probe_ip, None, GUEST_IP)])
    if read_net_frame(reply) != arp_frame(NET_MAC, GUEST_IP, NET_PEER_MAC, probe_ip):
        raise RuntimeError("guest did not answer a request for its Ethernet address")

    send_net_frames(net, [echo_request(probe_ip, 1, bad_ip=True),
                          echo_request(probe_ip, 2, truncated=True),
                          echo_request(probe_ip, 3, bad_icmp=True),
                          echo_request(probe_ip, 4)])
    echo = read_net_frame(reply)
    # The valid request is the only frame that may produce a reply.
    if (echo[:14] != NET_PEER_MAC + NET_MAC + b"\x08\x00" or len(echo) != 60 or
            echo[16:18] != b"\x00\x21" or echo[23] != 1 or echo[26:34] != GUEST_IP + probe_ip or
            internet_checksum(echo[14:34]) or echo[34:36] != b"\0\0" or
            internet_checksum(echo[34:47]) or echo[38:47] != b"\x00\x04\x00\x01\x00echo" or
            echo[47:] != bytes(13)):
        raise RuntimeError("only the valid IPv4/ICMP Echo Request should produce an Echo Reply")

    valid = arp_frame(NET_PEER_MAC, PEER_IP, NET_MAC, GUEST_IP)
    invalid = bytearray(valid)
    invalid[22] ^= 0x04  # ARP sender MAC must match the Ethernet source.
    send_net_frames(net, [invalid, valid])
    for seq in range(5):
        frame = read_net_frame(reply)
        header = frame[14:34]
        if (frame[:14] != NET_PEER_MAC + NET_MAC + b"\x08\x00" or len(header) != 20 or
                internet_checksum(header) or
                header[0] != 0x45 or header[2:4] != b"\x00\x15" or header[9] != 253 or
                header[12:] != GUEST_IP + PEER_IP or frame[34:] != bytes([seq]) + bytes(25)):
            raise RuntimeError(f"ARP queue did not release expected IPv4 frame {seq}")
    if read_net_frame(reply) != arp_frame(NET_MAC, GUEST_IP, None, GATEWAY_IP):
        raise RuntimeError("expected off-link traffic to resolve the default gateway")
    # Leave the gateway request unanswered to exercise the guest's timed cleanup.


def exchange_arp_retry(net, reply, deadline):
    net.settimeout(max(0.01, min(3, deadline - time.monotonic())))
    if read_net_frame(reply) != arp_frame(NET_MAC, GUEST_IP, None, GATEWAY_IP):
        raise RuntimeError("expected a fresh ARP request after gateway expiry")
    send_net_frames(net, [arp_frame(NET_GATEWAY_MAC, GATEWAY_IP, NET_MAC, GUEST_IP)])
    for seq in (2, 3, 4):
        frame = read_net_frame(reply)
        header = frame[14:34]
        if (frame[:14] != NET_GATEWAY_MAC + NET_MAC + b"\x08\x00" or len(header) != 20 or
                internet_checksum(header) or
                header[0] != 0x45 or header[2:4] != b"\x00\x15" or header[9] != 253 or
                header[12:] != GUEST_IP + OFFLINK_IP or frame[34:] != bytes([seq]) + bytes(25)):
            raise RuntimeError(f"gateway ARP retry did not send expected IPv4 frame {seq}")


def run(args, net=None, peer=None, reply=None):
    expected = str(args.expected_status).encode()
    pattern_cksum = host_cksum(probe_pattern())
    empty_cksum = host_cksum(b"")
    output = bytearray()
    line_start = 0
    suite_start = None
    stage = "boot and kernel selftests"
    print(f"[ {args.disk} ]", flush=True)
    deadline = time.monotonic() + TIMEOUT
    command = args.qemu
    pass_fds = ()
    if peer is not None:
        pass_fds = (peer.fileno(),)
        command = command + ["-append", "minux.test=virtio-net",
                             "-netdev", f"socket,id=test-net,fd={peer.fileno()}",
                             "-device", f"virtio-net-device,netdev=test-net,mac={NET_MAC.hex(':')}"]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, pass_fds=pass_fds)
    if peer is not None:
        peer.close()

    def report_suites():
        nonlocal line_start, suite_start
        while (end := output.find(b"\n", line_start)) >= 0:
            line = output[line_start:end].rstrip(b"\r")
            if line.startswith(b"[ RUN      ] "):
                suite_start = line_start
            elif line.startswith((b"[       OK ] ", b"[  FAILED  ] ")):
                print(line.decode(errors="replace"), flush=True)
                if line.startswith(b"[  FAILED  ] ") and suite_start is not None:
                    details = output[output.index(b"\n", suite_start) + 1:line_start]
                    sys.stdout.buffer.write(details)
                    sys.stdout.buffer.flush()
                suite_start = None
            line_start = end + 1

    def read_chunk(waiting_for):
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([proc.stdout], [], [], remaining)[0]:
            raise RuntimeError(f"QEMU timed out waiting for {waiting_for}")
        chunk = os.read(proc.stdout.fileno(), 4096)
        if chunk:
            output.extend(chunk)
            if not args.quiet:
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
            elif stage == "boot and kernel selftests":
                report_suites()
        return chunk

    def wait_for(marker, start=0):
        while True:
            pos = output.find(marker, start)
            if pos >= 0:
                return pos + len(marker)
            if not read_chunk(repr(marker)):
                raise RuntimeError(f"QEMU exited before {marker!r}")

    def wait_for_child_exec(path, start, parent_pid):
        marker = b": exec " + path + b"\r\n"
        end = wait_for(marker, start)
        match = re.search(rb"user task (\d+)" + re.escape(marker), output[start:end])
        if not match or match[1] == parent_pid:
            raise RuntimeError(f"{path!r} did not run in a child")
        return match[1], end

    def send(keys):
        proc.stdin.write(keys)
        proc.stdin.flush()

    try:
        # Boot disk and rootfs tests run before the interrupt sources are armed.
        disk = wait_for(b" bytes, read-write\r\n", wait_for(b"virtio-blk: "))
        rootfs = wait_for(b"\n[ RUN      ] rootfs\r\n", disk)
        irq = wait_for(b"PLIC: base=", rootfs)
        timer = wait_for(f"timer: {args.hz} Hz, timebase: ".encode(), irq)
        runtime = wait_for(b"\n[ RUN      ] preempt\r\n", timer)
        if net is not None:
            runtime = wait_for(b"virtio-net test: ready\r\n", runtime)
            stage = "virtio-net frame exchange"
            exchange_net_frames(net, reply, deadline)
            print("[       OK ] virtio-net host frame round trips (64)", flush=True)
            stage = "boot and kernel selftests"
            runtime = wait_for(b"arp test: queued\r\n", runtime)
            stage = "ARP and IPv4/ICMP frame exchange"
            exchange_arp(net, reply)
            stage = "boot and kernel selftests"
            runtime = wait_for(b"arp test: retry queued\r\n", runtime)
            stage = "ARP timeout re-resolution frame exchange"
            exchange_arp_retry(net, reply, deadline)
            print("[       OK ] ARP and IPv4/ICMP host frame exchange", flush=True)
            stage = "boot and kernel selftests"
        ready = wait_for(b": start /init\r\n", runtime)
        check_boot_reservations(output)
        summary = re.search(rb"==== (\d+)/(\d+) passed, (all OK|FAILED) ====", output[:ready])
        if not summary:
            raise RuntimeError("missing kernel selftest summary")
        if summary[1] != summary[2] or summary[3] == b"FAILED":
            raise AssertionError(f"kernel selftests: {int(summary[1])}/{int(summary[2])} passed")
        if int(summary[1]) < 643:
            raise RuntimeError(f"only {int(summary[1])} kernel checks ran (expected at least 643)")

        stage = "serial integration"
        init = re.search(rb"user task (\d+): start /init\r\n", output)
        if not init:
            raise RuntimeError("missing /init launch")
        hello_pid, hello_start = wait_for_child_exec(b"/bin/hello", init.end(), init[1])
        greeting = wait_for(b"hello from Minux libc\r\n", hello_start)
        hello_exit = wait_for(b"user task " + hello_pid + b": exit 37\r\n", greeting)
        hello_done = wait_for(b"init: reaped /bin/hello, status 37\r\n", hello_exit)
        disk_pid, disk_start = wait_for_child_exec(b"/disk/bin/child", hello_done, init[1])
        child_done = wait_for(b"user task " + disk_pid + b": exit " + expected + b"\r\n", disk_start)
        reaped = wait_for(b"init: reaped disk child, status " + expected + b"\r\n", child_done)
        console_done = wait_for(b"minux: hello through pipe\r\n", reaped)
        shell_start = wait_for(b"user task " + init[1] + b": exec /bin/sh\r\n", console_done)
        prompt = wait_for(PROMPT, shell_start)
        send(b"/bin/echo hello\n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", max(ready, prompt), init[1])
        hello = wait_for(b"hello\r\n", echo_start)
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", hello))

        send(b"/bin/missing\n")
        failed = wait_for(b"sh: cannot execute /bin/missing\r\n", prompt)
        prompt = wait_for(PROMPT, wait_for(b": exit 127\r\n", failed))

        # Both successful and failed commands are recalled; Down restores the draft.
        send(b"echo draft")
        draft = wait_for(b"echo draft", prompt)
        send(b"\x1b[A")
        recalled = wait_for(b"/bin/missing\x1b[K", draft)
        send(b"\x1bOA")
        recalled = wait_for(b"/bin/echo hello\x1b[K", recalled)
        # An extra Up at the oldest entry must not wrap to the newest one.
        send(b"\x1b[A\x1b[B")
        recalled = wait_for(b"/bin/missing\x1b[K", recalled)
        send(b"\x1bOB")
        restored = wait_for(b"echo draft\x1b[K", recalled)
        # An extra Down at the draft is a no-op, and the restored line is executable.
        send(b"\x1b[B!\n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", restored, init[1])
        draft_output = wait_for(b"draft!\r\n", echo_start)
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", draft_output))

        # Re-execute the failed command through history, not by typing it again.
        send(b"\x1b[A")
        recalled = wait_for(b"echo draft!\x1b[K", prompt)
        send(b"\x1b[A")
        recalled = wait_for(b"/bin/missing\x1b[K", recalled)
        send(b"\n")
        failed = wait_for(b"sh: cannot execute /bin/missing\r\n", recalled)
        prompt = wait_for(PROMPT, wait_for(b": exit 127\r\n", failed))
        # Blank lines and Ctrl-C-cancelled input do not become history entries.
        send(b" \t\n")
        prompt = wait_for(PROMPT, prompt)
        send(b"abandoned-history\x03")
        cancelled = wait_for(b"abandoned-history^C\r\n", prompt)
        send(b"\x1b[A")
        recalled = wait_for(b"/bin/missing\x1b[K", cancelled)
        send(b"\x03")
        prompt = wait_for(b"^C\r\n", recalled)

        long_text = b"long-" + b"x" * 260 + b"-end"
        send(b"/bin/echo " + long_text + b"\n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", prompt, init[1])
        long_out = wait_for(long_text + b"\r\n", echo_start)
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", long_out))

        # Insert between two quotes, erase a typo, then edit on both sides of the 'o'.
        send(b'\x1b[D\x7fecho ""\x1b[Dhex\x7flo\x1b[Dl')
        painted = wait_for(b'echo "hello"\x1b[K', prompt)
        send(b"\x1b[C!\n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", painted, init[1])
        hello = wait_for(b"hello!\r\n", echo_start)
        if output[echo_start:hello] != b"hello!\r\n":
            raise RuntimeError("in-line editing changed the quoted argument")
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", hello))
        send(b"/bin/echo" + b" x" * 32 + b"\n")
        too_many = wait_for(b"sh: argument list too long\r\n", prompt)
        prompt = wait_for(PROMPT, wait_for(b": exit 126\r\n", too_many))
        send(b"  \t\n")
        prompt = wait_for(PROMPT, prompt)
        send(b"  /bin/echo\tstill   here \n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", prompt, init[1])
        recovered = wait_for(b"still here\r\n", echo_start)
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", recovered))

        send(b"/bin/cat\n")
        cat_pid, cat_start = wait_for_child_exec(b"/bin/cat", prompt, init[1])
        send(TYPED)
        first_end = wait_for(TYPED, cat_start)
        # The unfinished line is echoed immediately, while cat stays blocked.
        tick_end = wait_for(f"timer: {args.hz} ticks\r\n".encode(), first_end)
        send(b"\x7f\be\r")
        echoed = wait_for(b"\b \b\b \be\r\n", tick_end)
        delivered = wait_for(EDITED_LINE, echoed)
        # Nonempty Ctrl-D submits bytes without a newline; the next read waits again.
        send(b"tail\x04")
        partial = wait_for(b"tailtail", delivered)
        send(b"IRQ-two\n")
        complete = wait_for(b"IRQ-two\r\nIRQ-two\r\n", partial)
        send(b"\x04")
        cat_exit = wait_for(b"user task " + cat_pid + b": exit 0\r\n", complete)
        if PROMPT in output[cat_start:cat_exit]:
            raise RuntimeError("shell prompted while cat still owned stdin")
        prompt = wait_for(PROMPT, cat_exit)
        # cat's canonical stdin must not leak into the shell command history.
        send(b"\x1b[A")
        cat_recalled = wait_for(b"/bin/cat\x1b[K", prompt)
        send(b"\x1b[B")
        wait_for(b"\x1b8\x1b[K", cat_recalled)

        def command_output(command):
            nonlocal prompt
            send(command + b"\n")
            start = wait_for(command + b"\r\n", prompt)
            prompt = wait_for(PROMPT, start)
            return bytes(output[start:prompt - len(PROMPT)])

        def open_vim(path, marker):
            send(b"/bin/vim " + path + b"\n")
            start = wait_for(b": exec /bin/vim\r\n", prompt)
            alternate = wait_for(b"\x1b[?1049h", start)
            return wait_for(marker, alternate)

        def wait_vim_exit(start):
            nonlocal prompt
            restored = wait_for(b"\x1b[?1049l", start)
            exited = wait_for(b": exit 0\r\n", restored)
            prompt = wait_for(PROMPT, exited)

        # Boot must leave /tmp clean (no leftover /tmp/fd-demo).
        tmp_listing = command_output(b"ls -a /tmp")
        if not re.search(rb"user task (\d+): exec /bin/ls\r\n\.  \.\.\r\nuser task \1: exit 0\r\n",
                         tmp_listing):
            raise RuntimeError(f"expected /tmp to start empty without /tmp/fd-demo: {tmp_listing!r}")

        # New file: arrows are parsed by vim, erase/Enter edit data, and :w writes exact bytes.
        screen = open_vim(b"/tmp/vim-test", b"[New File]")
        send(b"iabc\x1b[D\x7f\rB\t\x1b[A\x1b[B\x1b[C\x1b[D\x1b:w\r")
        written = wait_for(b"5 bytes written", screen)
        if b"B       c" not in output[screen:written]:
            raise RuntimeError("vim did not expand a tab to the next 8-column tab stop")
        send(b":q\r")
        wait_vim_exit(written)
        # Leaving raw mode preserves shell history; vim's input is not recorded.
        send(b"\x1b[A")
        vim_recalled = wait_for(b"/bin/vim /tmp/vim-test\x1b[K", prompt)
        send(b"\x1b[B")
        wait_for(b"\x1b8\x1b[K", vim_recalled)
        vim_cksum = host_cksum(b"a\nB\tc") + b" /tmp/vim-test"
        if vim_cksum not in command_output(b"cksum /tmp/vim-test"):
            raise RuntimeError("vim did not save the exact edited bytes")

        # Reopen and modify an existing file, reject :q while dirty, then discard with :q!.
        screen = open_vim(b"/tmp/vim-test", b"\x1b[1;1H\x1b[2Ka")
        send(b"iX\x1b:q\r")
        refused = wait_for(b"unsaved changes", screen)
        if b": exit 0\r\n" in output[screen:refused]:
            raise RuntimeError("vim exited via :q with unsaved changes")
        send(b":q!\r")
        wait_vim_exit(refused)
        if vim_cksum not in command_output(b"cksum /tmp/vim-test"):
            raise RuntimeError("vim :q! changed the file on disk")

        # A second reopen also exercises truncation when new contents are saved with :wq.
        screen = open_vim(b"/tmp/vim-test", b"\x1b[1;1H\x1b[2Ka")
        send(b"iZ\x1b:wq\r")
        wait_vim_exit(screen)
        vim_cksum = host_cksum(b"Za\nB\tc") + b" /tmp/vim-test"
        if vim_cksum not in command_output(b"cksum /tmp/vim-test"):
            raise RuntimeError("vim :wq did not update an existing file")

        # Ctrl-C must restore canonical input even though vim cannot run user-mode cleanup.
        screen = open_vim(b"/tmp/vim-signal", b"[New File]")
        send(b"iabc")
        dirty = wait_for(b"/tmp/vim-signal [+]  -- INSERT --", screen)
        send(b"\x03")
        killed = wait_for(b": signal 2\r\n", dirty)
        restored = wait_for(b"\x1b[?1049l", killed)
        prompt = wait_for(PROMPT, restored)
        send(b"echo raw-ok\x1b[D\x1b[D\x7f\n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", prompt, init[1])
        canonical = wait_for(b"rawok\r\n", echo_start)
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", canonical))
        command_output(b"rm -f /tmp/vim-test /tmp/vim-signal")

        command_output(b"/bin/echo longer contents >/tmp/out")
        pipeline = command_output(b"/bin/echo hello | /bin/cat > /tmp/out")
        pids = []
        for name in (b"echo", b"cat"):
            match = re.search(rb"user task (\d+): exec /bin/" + name + rb"\r\n", pipeline)
            if not match or b"user task " + match[1] + b": exit 0\r\n" not in pipeline:
                raise RuntimeError(f"pipeline {name!r} did not finish before the prompt")
            pids.append(match[1])
        if pids[0] == pids[1] or init[1] in pids or b"hello\r\n" in pipeline:
            raise RuntimeError("unexpected pipeline processes or output on the console")
        readback = command_output(b"/bin/cat < /tmp/out")
        if not re.search(rb": exec /bin/cat\r\nhello\r\nuser task \d+: exit 0\r\n", readback):
            raise RuntimeError("redirected file did not contain exactly the new line")
        command_output(b"echo first>>/tmp/append-serial")
        command_output(b"echo second | cat >> /tmp/append-serial")
        appended = command_output(b"cat < /tmp/append-serial")
        if not re.search(rb": exec /bin/cat\r\nfirst\r\nsecond\r\nuser task \d+: exit 0\r\n", appended):
            raise RuntimeError("shell >> redirection did not create and append in order")
        command_output(b"cd /tmp")
        counted = command_output(b'echo "hello Minux" | cat | wc -l > count')
        count = command_output(b"cat < count")
        if (b": exec /bin/wc\r\n" not in counted or
                not re.search(rb"user task (\d+): exec /bin/cat\r\n1\r\nuser task \1: exit 0\r\n", count)):
            raise RuntimeError("wc -l via PATH did not write the pipeline line count")
        command_output(b"cd /")
        # The ramfs pattern has 68 newlines, embedded NULs and a final unterminated fragment.
        for path, line, status in [
            (b"/disk/share/many/entry-00-multi-block-dir", b"0", b"0"),
            (b"/test/truncated", b"0", b"0"),
            (b"/disk/share/probe/pattern", b"68", b"0"),
            (b"/tmp", b"wc: read failed", b"1"),
        ]:
            result = command_output(b"wc -l < " + path)
            wc_output = (rb"user task (\d+): exec /bin/wc\r\n" + re.escape(line)
                         + rb"\r\nuser task \1: exit " + status + rb"\r\n")
            if not re.search(wc_output, result):
                raise RuntimeError(f"unexpected wc -l output or status for {path!r}")

        pattern_path = b"/disk/share/probe/pattern"
        empty_path = b"/disk/share/many/entry-00-multi-block-dir"
        missing_path = b"/disk/share/probe/no-such-cksum-file"
        pattern_file_output = pattern_cksum + b" " + pattern_path
        missing_error = b"cksum: open " + missing_path + b": No such file or directory"
        for command, text, status in [
            (b"cksum " + pattern_path, pattern_file_output, b"0"),
            (b"cat " + pattern_path + b" | cksum", pattern_cksum, b"0"),
            (b"cksum " + empty_path, empty_cksum + b" " + empty_path, b"0"),
            (b"cksum " + missing_path + b" " + pattern_path,
             missing_error + b"\r\n" + pattern_file_output, b"1"),
        ]:
            result = command_output(command)
            expected_output = (rb"user task (\d+): exec /bin/cksum\r\n"
                               rb"(?:user task \d+: (?:exec /bin/cat|exit 0)\r\n)*"
                               + re.escape(text) + rb"\r\nuser task \1: exit " + status + rb"\r\n")
            if not re.search(expected_output, result):
                raise RuntimeError(f"{command!r} expected {text!r} and exit {status!r}, got {result!r}")

        empty_input = b" < " + empty_path
        for cksum_args, text, status in [
            (b"--format", b"4294967295 18446744073709551615 minux %", b"0"),
            (b"--short-write" + empty_input, b"4294967295 0", b"0"),
            (b"--fail-write" + empty_input,
             b"/test/cksum: ferror <stdout>: Input/output error", b"1"),
            (b"-x", b"usage: /test/cksum [file ...]", b"1"),
            (b"/no-such-cksum-file",
             b"/test/cksum: open /no-such-cksum-file: No such file or directory", b"1"),
        ]:
            result = command_output(b"/test/cksum " + cksum_args)
            expected_output = (rb"user task (\d+): exec /test/cksum\r\n" + re.escape(text)
                               + rb"\r\nuser task \1: exit " + status + rb"\r\n")
            if not re.search(expected_output, result):
                raise RuntimeError(f"unexpected cksum stdio output or status for {cksum_args!r}: {result!r}")

        for command, message in [
            (b"/bin/echo ignored |", b"sh: missing command"),
            (b"/bin/echo ignored >", b"sh: missing redirection path"),
            (b"/bin/cat </tmp/no-such-file | /bin/cat", b"sh: cannot open /tmp/no-such-file"),
            (b"cat /disk/share/probe/pattern | missing | cat", b"sh: cannot execute missing"),
            (b"cat /disk/share/probe/pattern | cat </tmp/missing | cat", b"sh: cannot open /tmp/missing"),
        ]:
            if message not in command_output(command):
                raise RuntimeError(f"missing shell diagnostic for {command!r}")

        command_output(b"""echo "a|b<c>d" '' ab" cd"|cat>'/tmp/quoted file'""")
        for command, message in [
            (b"""echo overwrite>'/tmp/quoted file'|cat|cat "open""", b"unmatched quote"),
            (b"echo 'open", b"unmatched quote"),
            (b"|cat", b"invalid pipeline"),
            (b"echo bad||cat", b"invalid pipeline"),
            (b"echo bad|cat|  ", b"missing command"),
            (b"echo bad|cat|cat<", b"missing redirection path"),
            (b"echo bad>>", b"missing redirection path"),
            (b"echo bad>>>/tmp/x", b"missing redirection path"),
            (b"echo bad>|cat", b"missing redirection path"),
        ]:
            result = command_output(command)
            if b"sh: " + message not in result or b": exec " in result:
                raise RuntimeError(f"shell did not reject the whole line for {command!r}")
        readback = command_output(b'cat<"/tmp/quoted file"')
        if b"\r\na|b<c>d  ab cd\r\n" not in readback:
            raise RuntimeError("quoted pipeline output changed or shell failed to recover")

        command_output(b"mkdir -p /tmp/tooltest/sub")
        command_output(b"echo alpha | tee /tmp/tooltest/log")
        command_output(b"echo beta-2 >> /tmp/tooltest/log")
        command_output(b"echo gamma-3 >> /tmp/tooltest/log")
        command_output(b"cp /tmp/tooltest/log /tmp/tooltest/sub/copy")
        command_output(b"mv /tmp/tooltest/sub/copy /tmp/tooltest/sub/moved")
        pipe_out = command_output(b"grep -E '[0-9]' /tmp/tooltest/sub/moved | head -n 1")
        if b"\r\nbeta-2\r\n" not in pipe_out:
            raise RuntimeError(f"unexpected grep | head output: {pipe_out!r}")
        tail_out = command_output(b"tail -n 1 /tmp/tooltest/sub/moved")
        if b"\r\ngamma-3\r\n" not in tail_out:
            raise RuntimeError(f"unexpected tail output: {tail_out!r}")
        command_output(b"rm -rf /tmp/tooltest")

        # Tab completion: unique file, shared prefix listing, directory chaining and command completion.
        command_output(b"mkdir -p /tmp/tabtest/sub")
        command_output(b"echo hello-tab > /tmp/tabtest/hello.c")
        command_output(b"echo one-tab > /tmp/tabtest/shared-one")
        command_output(b"echo two-tab > /tmp/tabtest/shared-two")
        command_output(b"echo sub-tab > /tmp/tabtest/sub/nested")
        command_output(b"cd /tmp/tabtest")

        send(b"cat he\t")
        completed = wait_for(b"cat hello.c ", prompt)
        send(b"\n")
        tab_out = wait_for(b"hello-tab\r\n", completed)
        prompt = wait_for(PROMPT, wait_for(b": exit 0\r\n", tab_out))

        send(b"cat sh\t")
        listed = wait_for(b"shared-one  shared-two\r\n", prompt)
        redrawn = wait_for(PROMPT + b"\x1b7cat shared-", listed)
        send(b"o\t\n")
        tab_one = wait_for(b"one-tab\r\n", redrawn)
        prompt = wait_for(PROMPT, wait_for(b": exit 0\r\n", tab_one))

        # Directory completion appends '/' and allows chained completion in one burst.
        send(b"cat su\tn\t\n")
        tab_sub = wait_for(b"sub-tab\r\n", prompt)
        prompt = wait_for(PROMPT, wait_for(b": exit 0\r\n", tab_sub))

        # Re-anchored prompt after listing keeps cursor editing and history working.
        send(b"cat s\t")
        listed = wait_for(b"shared-one  shared-two  sub/\r\n", prompt)
        redrawn = wait_for(PROMPT + b"\x1b7cat s", listed)
        send(b"\x1b[A")
        recalled = wait_for(b"cat sub/nested \x1b[K", redrawn)
        send(b"\x03")
        prompt = wait_for(b"^C\r\n", recalled)

        # Command completion via PATH.
        send(b"ec\ttab-cmd\n")
        tab_cmd = wait_for(b"tab-cmd\r\n", prompt)
        prompt = wait_for(PROMPT, wait_for(b": exit 0\r\n", tab_cmd))

        # Terminal clear command via tab completion and -x option.
        send(b"cl\t\n")
        clear_tab = wait_for(b": exec /bin/clear\r\n\x1b[H\x1b[2J\x1b[3J", prompt)
        prompt = wait_for(PROMPT, wait_for(b": exit 0\r\n", clear_tab))
        clear_x_out = command_output(b"clear -x")
        if not re.search(rb"user task (\d+): exec /bin/clear\r\n\x1b\[H\x1b\[2Juser task \1: exit 0\r\n",
                         clear_x_out):
            raise RuntimeError(f"unexpected clear -x output: {clear_x_out!r}")

        send(b"/test/poll tty\n")
        poll_pid, poll_start = wait_for_child_exec(b"/test/poll", prompt, init[1])
        waiting = wait_for(b"ppoll tty waiting\r\n", poll_start)
        send(b"tty-ready")
        partial_input = wait_for(b"tty-ready", waiting)
        send(b"\n")
        woke = wait_for(b"ppoll tty woke\r\n", partial_input)
        prompt = wait_for(PROMPT, wait_for(b"user task " + poll_pid + b": exit 0\r\n", woke))

        command_output(b"cd /")
        command_output(b"rm -rf /tmp/tabtest")

        def status_output(command, path):
            out = command_output(command)
            task = re.search(rb"user task (\d+): exec " + re.escape(path) + rb"\r\n", out)
            if not task or b"user task " + task[1] + b": exit 0\r\n" not in out:
                raise RuntimeError(f"status command failed for {command!r}: {out!r}")
            return out, task[1]

        def proc_memory():
            out = command_output(b"cat /proc/meminfo")
            values = re.search(rb"MemTotal: (\d+) kB\r\nMemFree: (\d+) kB", out)
            if not values:
                raise RuntimeError(f"unexpected /proc/meminfo output: {out!r}")
            return int(values[1]), int(values[2])

        total, available = proc_memory()
        free_out, _ = status_output(b"free", b"/bin/free")
        values = re.search(rb"(?m)^Mem: +(\d+) +(\d+) +(\d+)\r$", free_out)
        if not values or not re.search(rb"(?m)^ *total +used +free\r$", free_out):
            raise RuntimeError(f"unexpected free output: {free_out!r}")
        free_total, used, free_kb = (int(value) for value in values.groups())
        # cat and free each allocate their own task, ELF and I/O pages.
        if free_total != total or used + free_kb != total or abs(free_kb - available) > 256:
            raise RuntimeError(f"free disagrees with /proc/meminfo: {free_out!r}")

        def uptime_cs(out, pattern):
            value = re.search(pattern, out)
            if not value:
                raise RuntimeError(f"unexpected uptime output: {out!r}")
            return int(value[1]) * 100 + int(value[2])

        uptime_pattern = rb"(?m)^(\d+)\.(\d{2})\r$"
        before = uptime_cs(command_output(b"cat /proc/uptime"), uptime_pattern)
        uptime_out, _ = status_output(b"uptime", b"/bin/uptime")
        shown = uptime_cs(uptime_out, rb"(?m)^up (\d+)\.(\d{2}) seconds\r$")
        after = uptime_cs(command_output(b"cat /proc/uptime"), uptime_pattern)
        if not before <= shown <= after:
            raise RuntimeError(f"uptime disagrees with /proc/uptime: {uptime_out!r}")

        idle_stat = command_output(b"cat /proc/0/stat")
        if not re.search(rb"(?m)^0 \(idle\) R 0 0\r$", idle_stat):
            raise RuntimeError(f"unexpected /proc/0/stat output: {idle_stat!r}")

        stat_out = command_output(b"cat /proc/" + init[1] + b"/stat")
        shell_stat = re.search(rb"(?m)^" + init[1] + rb" \(([^\r\n]+)\) [RSDZ] (\d+) (\d+)\r$",
                               stat_out)
        for ps_cmd in (b"ps", b"ps -u", b"ps --"):
            ps_out, ps_pid = status_output(ps_cmd, b"/bin/ps")
            shell_row = re.search(rb"(?m)^ *" + init[1] + rb" +(\d+) +(\d+) +[RSDZ] ([^\r\n]+)\r$",
                                  ps_out)
            if (not shell_stat or not shell_row or
                    shell_row.groups() != (shell_stat[2], shell_stat[3], shell_stat[1]) or
                    not re.search(rb"(?m)^ *PID +PPID +PGID +STAT +COMMAND\r$", ps_out) or
                    not re.search(rb"(?m)^ *" + ps_pid + rb" +" + init[1] + rb" +\d+ +R ps\r$", ps_out) or
                    re.search(rb"(?m)^ *0 +", ps_out) or b"[idle]" in ps_out):
                raise RuntimeError(f"{ps_cmd!r} disagrees with user-only /proc PID data: {ps_out!r}")

        ps_k_out, ps_k_pid = status_output(b"ps -k", b"/bin/ps")
        if (not re.search(rb"(?m)^ *PID +PPID +PGID +STAT +COMMAND\r$", ps_k_out) or
                not re.search(rb"(?m)^ *0 +0 +0 +R \[idle\]\r$", ps_k_out) or
                re.search(rb"(?m)^ *" + init[1] + rb" +", ps_k_out) or
                re.search(rb"(?m)^ *" + ps_k_pid + rb" +", ps_k_out)):
            raise RuntimeError(f"ps -k did not list only kernel tasks: {ps_k_out!r}")

        for ps_all_cmd in (b"ps -a", b"ps -e", b"ps -uk", b"ps -u -k"):
            ps_all_out, ps_all_pid = status_output(ps_all_cmd, b"/bin/ps")
            idle_match = re.search(rb"(?m)^ *0 +0 +0 +R \[idle\]\r$", ps_all_out)
            sh_match = re.search(rb"(?m)^ *" + init[1] + rb" +\d+ +\d+ +[RSDZ] [^\r\n]+\r$", ps_all_out)
            self_match = re.search(rb"(?m)^ *" + ps_all_pid + rb" +" + init[1] + rb" +\d+ +R ps\r$", ps_all_out)
            if (not idle_match or not sh_match or not self_match or
                    not (idle_match.start() < sh_match.start() < self_match.start())):
                raise RuntimeError(f"{ps_all_cmd!r} did not list kernel and user tasks in PID order: {ps_all_out!r}")

        for bad_ps in (b"ps -z", b"ps extra"):
            bad_out = command_output(bad_ps)
            if (b"usage: ps [-aeuk]\r\n" not in bad_out or
                    not re.search(rb"user task \d+: exit 1\r\n", bad_out)):
                raise RuntimeError(f"unexpected error output for {bad_ps!r}: {bad_out!r}")

        for race_cmd in (b"/test/ps-race", b"/test/ps-race -a"):
            race_out, _ = status_output(race_cmd, b"/test/ps-race")
            if race_out.count(b" ps-race\r\n") != 2 or b"ps:" in race_out:
                raise RuntimeError(f"{race_cmd!r} did not skip the reaped PID and list its successor: {race_out!r}")

        recovery = command_output(b"/test/commands pipeline-recovery")
        probe = re.search(rb"user task (\d+): exec /test/commands\r\n", recovery)
        if not probe or b"user task " + probe[1] + b": exit 0\r\n" not in recovery:
            raise RuntimeError("script failed repeated pipeline recovery or argv checks")

        if command_output(b"cd /disk/bin"):
            raise RuntimeError("unexpected output from builtin cd /disk/bin")
        cd_pipeline = command_output(b"cd / | cd /tmp | cat")
        if len(re.findall(rb"user task \d+: exit 0\r\n", cd_pipeline)) != 3:
            raise RuntimeError("pipeline with builtin cd did not finish all three stages")
        pwd_out = command_output(b"pwd")
        if not re.search(rb": exec /bin/pwd\r\n/disk/bin\r\nuser task \d+: exit 0\r\n", pwd_out):
            raise RuntimeError("pwd did not report /disk/bin")
        ls_out = command_output(b"ls")
        if not re.search(rb": exec /bin/ls\r\nchild\r\nuser task \d+: exit 0\r\n", ls_out):
            raise RuntimeError("ls in /disk/bin did not list exactly child")
        child_out = command_output(b"./child")
        if not re.search(rb": exec \./child\r\nuser task \d+: exit " + expected + rb"\r\n", child_out):
            raise RuntimeError(f"./child did not exit with {expected!r}")
        echo_ok = command_output(b"echo ok")
        if not re.search(rb": exec /bin/echo\r\nok\r\nuser task \d+: exit 0\r\n", echo_ok):
            raise RuntimeError("echo ok via PATH failed inside /disk/bin")
        cd_err = command_output(b"cd /no-such")
        if b"sh: cd: /no-such: No such file or directory\r\n" not in cd_err:
            raise RuntimeError("missing diagnostic for cd /no-such")
        if b"/disk/bin\r\n" not in command_output(b"pwd"):
            raise RuntimeError("failed cd altered shell working directory")
        if command_output(b"cd .."):
            raise RuntimeError("unexpected output from cd ..")
        if b"/disk\r\n" not in command_output(b"pwd"):
            raise RuntimeError("cd .. from /disk/bin did not reach /disk")
        if command_output(b"cd .."):
            raise RuntimeError("unexpected output from cd .. at mount root")
        if not re.search(rb": exec /bin/pwd\r\n/\r\nuser task \d+: exit 0\r\n", command_output(b"pwd")):
            raise RuntimeError("cd .. across /disk mount did not return to /")

        def wait_for_stage_execs(path, start, count):
            pids = set()
            for _ in range(count):
                pid, start = wait_for_child_exec(path, start, init[1])
                if pid in pids:
                    raise RuntimeError("pipeline stages shared the same PID")
                pids.add(pid)
            return pids, start

        # 1. Ctrl-C at the prompt flushes uncommitted bytes without killing the shell.
        send(b"abandoned\x03")
        ctrl_c_prompt = wait_for(b"abandoned^C\r\n", prompt)
        send(b"echo prompt-ok\n")
        echo_pid, echo_start = wait_for_child_exec(b"/bin/echo", ctrl_c_prompt, init[1])
        prompt_ok = wait_for(b"prompt-ok\r\n", echo_start)
        if b"abandonedprompt-ok" in output[ctrl_c_prompt:prompt_ok]:
            raise RuntimeError("Ctrl-C at prompt did not flush uncommitted input")
        prompt = wait_for(PROMPT, wait_for(b"user task " + echo_pid + b": exit 0\r\n", prompt_ok))

        # 2. Pass a line through all three stages before interrupting their next read.
        send(b"cat | cat | cat\n")
        pipe_start = wait_for(b"cat | cat | cat\r\n", prompt)
        cat_pids, cats_ready = wait_for_stage_execs(b"/bin/cat", pipe_start, 3)
        send(b"three-stage-data\n")
        tty_echo = wait_for(b"three-stage-data\r\n", cats_ready)
        delivered = wait_for(b"three-stage-data\r\n", tty_echo)
        if PROMPT in output[pipe_start:delivered]:
            raise RuntimeError("shell prompted while the three-stage pipeline was active")
        send(b"discard-me\x03")
        intr_echo = wait_for(b"discard-me^C\r\n", delivered)
        prompt = wait_for(PROMPT, intr_echo)
        segment = bytes(output[pipe_start:prompt - len(PROMPT)])
        for pid in cat_pids:
            if b"user task " + pid + b": signal 2\r\n" not in segment:
                raise RuntimeError(f"pipeline stage {pid!r} did not exit on SIGINT before prompt")
        if b"discard-me\r\n" in segment:
            raise RuntimeError("uncommitted text before Ctrl-C leaked into the pipeline")
        if not re.search(rb": exec /bin/echo\r\nafter-cat\r\nuser task \d+: exit 0\r\n",
                         command_output(b"echo after-cat")):
            raise RuntimeError("command after the interrupted three-stage pipeline failed")

        # 3. Ctrl-C while left cat is blocked in pipe_write (>4 KiB) and right cat is on TTY.
        send(b"cat /disk/share/probe/pattern | cat /dev/console\n")
        wpipe_start = wait_for(b"cat /disk/share/probe/pattern | cat /dev/console\r\n", prompt)
        wpipe_pids, wpipe_ready = wait_for_stage_execs(b"/bin/cat", wpipe_start, 2)
        send(b"\x03")
        wait_for(b"^C\r\n", wpipe_ready)
        prompt = wait_for(PROMPT, wpipe_ready)
        wpipe_seg = bytes(output[wpipe_start:prompt - len(PROMPT)])
        for pid in wpipe_pids:
            if b"user task " + pid + b": signal 2\r\n" not in wpipe_seg:
                raise RuntimeError(f"blocked pipe_write child {pid!r} did not exit on SIGINT")
        if not re.search(rb": exec /bin/echo\r\nafter-wpipe\r\nuser task \d+: exit 0\r\n",
                         command_output(b"echo after-wpipe")):
            raise RuntimeError("command after interrupted pipe_write failed")

        # 4. Ctrl-C as soon as the first stage of a three-stage pipeline execs.
        send(b"cat | cat | cat\n")
        early_start = wait_for(b"cat | cat | cat\r\n", prompt)
        first_cat, first_exec = wait_for_child_exec(b"/bin/cat", early_start, init[1])
        send(b"\x03")
        wait_for(b"^C\r\n", first_exec)
        prompt = wait_for(PROMPT, first_exec)
        early_seg = bytes(output[early_start:prompt - len(PROMPT)])
        early_kills = set(re.findall(rb"user task (\d+): signal 2\r\n", early_seg))
        if len(early_kills) != 3 or first_cat not in early_kills or init[1] in early_kills:
            raise RuntimeError("early Ctrl-C did not terminate all three pipeline stages")
        if not re.search(rb": exec /bin/echo\r\nstartup-ok\r\nuser task \d+: exit 0\r\n",
                         command_output(b"echo startup-ok")):
            raise RuntimeError("shell did not recover after early startup Ctrl-C")

        # Pause the test shell after assigning its first child, before forking the second.
        send(b"/test/sh\n")
        nested, nested_exec = wait_for_child_exec(b"/test/sh", prompt, init[1])
        prompt = wait_for(PROMPT, nested_exec)
        send(b"cat | cat | cat\n")
        assembling = wait_for(b"test: assembling foreground group\r\n", prompt)
        send(b"\x03\n")
        interrupted = wait_for(b"^C\r\n", assembling)
        prompt = wait_for(PROMPT, interrupted)
        segment = bytes(output[assembling:prompt])
        killed = set(re.findall(rb"user task (\d+): signal 2\r\n", segment))
        if len(killed) != 3 or nested in killed or b": exec /bin/cat" in segment:
            raise RuntimeError("Ctrl-C during group assembly did not cancel all three stages before exec")
        if b"\r\nhandoff-ok\r\n" not in command_output(b"echo handoff-ok"):
            raise RuntimeError("test shell did not recover after interrupted group assembly")
        send(b"\x04")
        prompt = wait_for(PROMPT, wait_for(b"user task " + nested + b": exit 0\r\n", prompt))

        # Seventeen distinct commands evict the oldest one from the 16-entry ring.
        for i in range(17):
            command_output(f"echo cap-{i:02d}".encode())
        painted = prompt
        for i in range(16, 0, -1):
            send(b"\x1b[A" if i % 2 else b"\x1bOA")
            painted = wait_for(f"echo cap-{i:02d}\x1b[K".encode(), painted)
        # The oldest retained entry is cap-01; extra Up cannot wrap to cap-16.
        send(b"\x1b[A\x1b[B")
        painted = wait_for(b"echo cap-02\x1b[K", painted)
        send(b"\x03")
        prompt = wait_for(b"^C\r\n", painted)
        command_output(b"echo history-cap-ok")

        send(b"\x04")
        wait_for(b"user task " + init[1] + b": exit 0\r\n", prompt)

        while read_chunk("QEMU shutdown"):
            pass
        proc.wait(timeout=max(0.1, deadline - time.monotonic()))

        if output.count(TYPED) != 1 or output.count(EDITED_LINE) != 1:
            raise RuntimeError("unexpected TTY echo or edited line")
        if not any(int(ticks) >= 2 * args.hz for ticks in re.findall(rb"timer: (\d+) ticks", output)):
            raise RuntimeError("timer did not continue after UART interrupts")
        if proc.returncode != 0:
            raise RuntimeError(f"QEMU exited with status {proc.returncode}")
        if args.image:
            stage = "host disk persistence"
            check_disk_persistence(args.origin, args.image)
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        if args.quiet:
            if suite_start is not None:
                # A panic or timeout can interrupt a suite before its result line.
                print("Unfinished suite (last serial output):", file=sys.stderr, flush=True)
                sys.stderr.buffer.write(output[suite_start:])
                sys.stderr.buffer.flush()
            else:
                tail = output[-4096:].decode(errors="replace").splitlines()[-20:]
                print("Last serial output:", "\n".join(tail) or "(no output)", sep="\n", file=sys.stderr)
        raise RuntimeError(f"{stage}: {exc}") from exc
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()

    if args.quiet:
        print("[       OK ] cksum (file, pipe, empty file and missing file)")
        print("[       OK ] free, uptime and ps (PATH, procfs and reaped PID)")
        print(f"[       OK ] serial integration (disk child exited {args.expected_status})")
        if args.image:
            print("[       OK ] host disk persistence")
        return
    print("Pre-buddy kernel, DTB and firmware reservations passed")
    print("Boot disk, rootfs, interrupt setup and /init startup order passed")
    print("Minux libc startup, argv/envp, write and main returning 37 passed")
    print("/tmp starts empty without /tmp/fd-demo")
    print(f"/init reaped /disk/bin/child with expected exit code {expected.decode()}")
    print("anonymous pipe, EOF and stdout via /dev/console passed")
    print("UART/PLIC, canonical stdin, echo, erase and Ctrl-D integration test passed")
    print("Shell foreground commands, argument parsing and recovery after errors passed")
    print("Shell pipeline, input/output redirection, truncation and error recovery passed")
    print("cksum file and pipe output matched host cksum, including empty and missing file cases")
    print("Script pipeline recovery after 32 failures, argv boundaries and exit status passed")
    print("Shell cd/pwd/ls, relative ./child, PATH lookup and .. across /disk mount passed")
    print("Status commands match procfs and ps continues after a PID is reaped")
    print("Foreground process groups, TTY Ctrl-C, SIGINT pipeline termination and recovery passed")
    if args.image:
        print("Host readback of written fixture sectors and unchanged neighboring sectors passed")


def main(args):
    if args.virtio_net:
        net, peer = socket.socketpair()
        with net, peer, net.makefile("rb") as reply:
            run(args, net, peer, reply)
    else:
        run(args)
    if args.image:
        check_disk_reboot(args.qemu)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disk", default="QEMU")
    parser.add_argument("--hz", type=int, default=100, help="expected kernel CONFIG_HZ")
    parser.add_argument("--origin", type=Path, help="unmodified source disk image")
    parser.add_argument("--image", type=Path, help="writable disk image passed to QEMU")
    parser.add_argument("--quiet", action="store_true", help="show one result per suite")
    parser.add_argument("--virtio-net", action="store_true", help="test Ethernet frames over a QEMU socket")
    parser.add_argument("expected_status", type=int)
    parser.add_argument("qemu", nargs=argparse.REMAINDER, help="QEMU command and arguments")
    args = parser.parse_args()
    if bool(args.origin) != bool(args.image):
        parser.error("--origin and --image must be provided together")
    if not args.qemu:
        parser.error("missing QEMU command")
    try:
        main(args)
    except (AssertionError, OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        raise SystemExit(f"[  FAILED  ] {args.disk}: {exc}") from exc
