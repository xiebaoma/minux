"""Cold-boot the x86-64 selftest images and exercise the COM1 shell and PCIe."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import tempfile
import time

from net_common import PROMPT, check_loopback_network


PCI_BDF = r"([0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7])"


class SerialConsole:
    def __init__(self, proc):
        self.proc = proc
        self.output = bytearray()

    def read(self, timeout, *, expect_exit=False):
        if not select.select([self.proc.stdout], [], [], timeout)[0]:
            return
        chunk = os.read(self.proc.stdout.fileno(), 8192)
        if not chunk:
            if expect_exit:
                return self.proc.wait(timeout=timeout)
            raise RuntimeError(f"QEMU exited unexpectedly ({self.proc.poll()})")
        self.output.extend(chunk)
        if re.search(rb"(?:Kernel panic - not syncing:|\[  FAILED  \])[^\n]*\n", self.output):
            raise RuntimeError("kernel selftest or boot failed")

    def wait_for(self, marker, start=0, timeout=30, count=1):
        deadline = time.monotonic() + timeout
        while self.output[start:].count(marker) < count:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RuntimeError(f"timed out waiting for {marker!r}")
            self.read(remaining)
        end = self.output.find(marker, start) + len(marker)
        for _ in range(count - 1):
            end = self.output.find(marker, end) + len(marker)
        return end

    def wait_exit(self, timeout=15):
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RuntimeError("timed out waiting for QEMU exit")
            status = self.read(remaining, expect_exit=True)
            if status is not None:
                return status

    def send(self, keys):
        self.proc.stdin.write(keys)
        self.proc.stdin.flush()

    def require_blocked(self, start, duration=0.25):
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            self.read(max(0, deadline - time.monotonic()))
            if PROMPT in self.output[start:]:
                raise RuntimeError("shell returned to its prompt before the foreground read")

    def command(self, command, expected=None, timeout=15):
        start = len(self.output)
        self.send(command + b"\r")
        end = self.wait_for(PROMPT, start, timeout=timeout)
        reply = bytes(self.output[start:end])
        if expected is not None and b"\r\n" + expected + b"\r\n" not in reply:
            raise RuntimeError(f"{command!r}: missing output line {expected!r}")
        return reply


def boot_command(args, target, directory, config=None):
    image = args.build_dir / target / "boot-fat32.img"
    if config is not None:
        image = shutil.copyfile(image, Path(directory) / image.name)
        cfg = Path(directory) / "MINUX.CFG"
        cfg.write_bytes(config)
        subprocess.run(["mcopy", "-i", image, cfg, "::/EFI/BOOT/MINUX.CFG"], check=True)
    variables = Path(directory) / "ovmf-vars.fd"
    shutil.copyfile(args.ovmf_vars, variables)
    return [arg.replace("{vars}", str(variables)).replace("{image}", str(image))
            for arg in args.qemu]


@contextmanager
def boot(args, target, log_dir, *, config=None, name=None):
    log = log_dir / f"{name or target or 'shell'}.log"
    with tempfile.TemporaryDirectory(prefix="minux-x86-") as directory:
        command = boot_command(args, target, directory, config)
        if target:
            command.append("-no-reboot")
        # Instruction-counted time makes sub-millisecond timer checks reproducible.
        if target in ("timer-test", "sched-test"):
            command.extend(["-icount", "shift=3,sleep=off"])
        proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        terminal = SerialConsole(proc)
        try:
            yield terminal
        except Exception:
            tail = bytes(terminal.output[-5000:])
            print(repr(tail) if b"\0" in tail else tail.decode(errors="replace"), flush=True)
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                rest, _ = proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                rest, _ = proc.communicate()
            terminal.output.extend(rest)
            log.write_bytes(terminal.output)


def test_serial_tx(terminal, init):
    # Match the complete ELF, including NULs and control bytes, after TTY ONLCR.
    payload = init.replace(b"\n", b"\r\n")
    start = len(terminal.output)
    terminal.send(b"cat init\r")
    start = terminal.wait_for(b"cat init\r\n", start)
    end = terminal.wait_for(PROMPT, start, timeout=15) - len(PROMPT)
    if terminal.output[start:end] != payload:
        raise RuntimeError(f"cat init: expected {len(payload)} bytes on COM1, got {end - start}")

    # Wait for actual TX progress before injecting RX on the same IRQ.
    command = b"cat" + b" init" * 16
    start = len(terminal.output)
    terminal.send(command + b"\r")
    start = terminal.wait_for(command + b"\r\n", start)
    terminal.wait_for(payload[:4096], start)
    terminal.send(b"\x03")
    end = terminal.wait_for(PROMPT, start, timeout=5)
    reply = terminal.output[start:end]
    if len(reply) >= 16 * len(payload) or b"^C\r\n" not in reply or b": signal 2\r\n" not in reply:
        raise RuntimeError("Ctrl-C failed to interrupt COM1 output")
    terminal.command(b"echo tx-recovered", b"tx-recovered")
    print(f"[       OK ] COM1 cat init ({len(payload)} bytes), Ctrl-C during TX and recovery", flush=True)


def test_shell(terminal, init):
    route = terminal.wait_for(b"Minux: COM1 IRQ 4 -> GSI 4, I/O APIC pin 4, vector 0x24")
    terminal.wait_for(PROMPT, route)
    test_serial_tx(terminal, init)
    terminal.command(b"ec\tuser-edit", b"user-edit")
    terminal.command(b"\x1b[A", b"user-edit")
    # A single UART burst can contain the shell command and its child's input.
    start = len(terminal.output)
    terminal.send(b"cat\rtype-ahead\r\x04")
    end = terminal.wait_for(PROMPT, start, timeout=5)
    if terminal.output[start:end].count(b"type-ahead\r\n") != 2:
        raise RuntimeError("shell lost input during canonical mode handoff to cat")
    terminal.command(b"ls /", b"bin  dev  init  proc  tmp")
    terminal.command(b"echo ok | wc -l", b"1")

    terminal.command(b"echo first > /tmp/note")
    terminal.command(b"echo second >> /tmp/note")
    terminal.command(b"cat /tmp/note | wc -l", b"2")
    terminal.command(b"mkdir /tmp/work")
    terminal.command(b"cp /tmp/note /tmp/work/copy")
    terminal.command(b"cd /tmp/work")
    terminal.command(b"pwd", b"/tmp/work")
    listing = terminal.command(b"ls -l")
    if not re.search(rb"\r\n-rw[-rwx]+\s+1\s+[^\r\n]*copy\r\n", listing):
        raise RuntimeError("ls -l did not return a regular file and its link count")
    terminal.command(b"cat copy", b"first")
    terminal.command(b"grep second copy | head -n 1", b"second")
    terminal.command(b"mv copy moved")
    terminal.command(b"cat moved", b"second")
    terminal.command(b"rm moved")
    terminal.command(b"cd /")
    terminal.command(b"rm -r /tmp/work")
    terminal.command(b"ls /tmp", b"note")

    payload = b"x" * 160
    terminal.command(b"echo " + payload + b" > /tmp/data0")
    for i in range(1, 6):
        previous = f"/tmp/data{i-1}".encode()
        terminal.command(b"cat " + previous + b" " + previous + f" > /tmp/data{i}".encode())
    terminal.command(b"cat /tmp/data5 | cat | wc -l", b"32")
    expected = subprocess.run(["cksum"], input=(payload + b"\n") * 32,
                              capture_output=True, check=True).stdout.strip()
    terminal.command(b"cat /tmp/data5 | cksum", expected)

    start = len(terminal.output)
    terminal.send(b"echo editX")
    terminal.wait_for(b"echo editX", start)
    terminal.require_blocked(start)
    terminal.send(b"\x7f\r")
    end = terminal.wait_for(PROMPT, start)
    if b"\b \b\r\nedit\r\n" not in terminal.output[start:end]:
        raise RuntimeError("COM1 canonical editing or backspace failed")

    start = len(terminal.output)
    terminal.send(b"cat | cat\r")
    terminal.wait_for(b"cat | cat\r\n", start)
    terminal.require_blocked(start)
    terminal.send(b"tty-ready\r")
    terminal.wait_for(b"tty-ready\r\n", start, count=2)
    terminal.require_blocked(start)
    start = len(terminal.output)
    terminal.send(b"\x03")
    end = terminal.wait_for(PROMPT, start)
    stopped = re.findall(rb"user task (\d+): signal 2\r\n", terminal.output[start:end])
    if b"^C\r\n" not in terminal.output[start:end] or len(set(stopped)) != 2:
        raise RuntimeError("Ctrl-C did not terminate both foreground pipeline members")
    terminal.command(b"echo recovered", b"recovered")
    ps = terminal.command(b"ps")
    if b" sh\r\n" not in ps or b" cat\r\n" in ps:
        raise RuntimeError("shell or foreground process reaping is incorrect")
    if not re.search(rb"\r\nMem:\s+\d+\s+\d+\s+\d+\r\n", terminal.command(b"free")):
        raise RuntimeError("free did not report memory counters")
    if not re.search(rb"\r\nup \d+\.\d{2} seconds\r\n", terminal.command(b"uptime")):
        raise RuntimeError("uptime did not report the monotonic clock")
    check_loopback_network(terminal)
    print("[       OK ] COM1 loopback ping and udpcat (0/17/1472 bytes, oversize, timeout and rebind)", flush=True)

    start = len(terminal.output)
    terminal.send(b"reboot\r")
    restarted = terminal.wait_for(b"Minux: reboot\r\n", start, timeout=15)
    booted = terminal.wait_for(b"Minux: COM1 IRQ 4 -> GSI 4, I/O APIC pin 4, vector 0x24", restarted, timeout=30)
    terminal.wait_for(PROMPT, booted, timeout=15)
    terminal.command(b"echo after-reboot", b"after-reboot")
    if b"Minux: ACPI FADT: poweroff=" not in terminal.output[restarted:booted]:
        raise RuntimeError("missing ACPI FADT poweroff discovery")

    start = len(terminal.output)
    terminal.send(b"poweroff\r")
    status = terminal.wait_exit(timeout=15)
    if status != 0 or b"Minux: power off\r\n" not in terminal.output[start:]:
        raise RuntimeError(f"poweroff did not exit QEMU cleanly (status={status})")
    print("[       OK ] COM1 shell, TTY editing, pipes, files, Ctrl-C, reboot and poweroff", flush=True)


def test_boot_config(args, log_dir):
    ip = b"minux.ip=192.168.77.2/24"
    for name, config, expected in (
        ("config", ip + b"\r\n", b"IPv4: minux.ip ignored, no eth0"),
        ("config-invalid", ip + b",192.168.78.1", b"IPv4: invalid minux.ip"),
        # The complete IP option would survive a silent truncation.
        ("config-overflow", (ip + b" ").ljust(256, b"x"), b"Minux: ignoring unreadable or invalid MINUX.CFG"),
    ):
        with boot(args, "", log_dir, config=config, name=name) as terminal:
            terminal.wait_for(PROMPT)
            if expected not in terminal.output:
                raise RuntimeError(f"{name}: missing {expected!r}")
            if name == "config-overflow" and b"hwinfo: cmdline=" in terminal.output:
                raise RuntimeError("oversized MINUX.CFG was partially applied")
            terminal.command(b"ping -c 1 127.0.0.1", b"1 packets transmitted, 1 received")
    print("[       OK ] UEFI MINUX.CFG, invalid IP, oversized input and loopback", flush=True)


def test_fault(terminal):
    expected = terminal.wait_for(b"Minux: page fault selftest expected RIP=")
    actual = terminal.wait_for(b"Minux: x86 exception vector=0x000000000000000e error=0x0000000000000002 RIP=", expected)
    end = terminal.wait_for(b"\r\n", actual)
    expected_frame = re.search(rb"expected RIP=(0x[0-9a-f]+) CR2=(0x[0-9a-f]+)\r\n",
                               terminal.output[:actual])
    actual_frame = re.search(rb"RIP=(0x[0-9a-f]+) CR2=(0x[0-9a-f]+)\r\n",
                             terminal.output[actual - len(b"RIP="):end])
    if not expected_frame or not actual_frame or expected_frame.groups() != actual_frame.groups():
        raise RuntimeError("page fault diagnosis did not match the expected RIP and CR2")
    rip, cr2 = (int(value, 16) for value in actual_frame.groups())
    if not 0xffff800000000000 <= rip < 0xffffc00000000000 or not 0 < cr2 < 0x0000800000000000:
        raise RuntimeError("expected a high-half kernel fault at its former low address")
    print("[       OK ] x86 high-half page fault diagnosis", flush=True)


def qmp_request(proc, execute):
    proc.stdin.write(json.dumps({"execute": execute}).encode() + b"\n")
    proc.stdin.flush()
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if not select.select([proc.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
            break
        line = proc.stdout.readline()
        if not line:
            raise RuntimeError("QEMU closed QMP")
        reply = json.loads(line)
        if "error" in reply:
            raise RuntimeError(f"QMP {execute}: {reply['error']}")
        if "return" in reply:
            return reply["return"]
    raise RuntimeError(f"timed out waiting for QMP {execute}")


def qmp_pci_inventory(buses):
    devices, bars, bridges = {}, {}, {}

    def visit(entries):
        for dev in entries:
            bdf = f"0000:{dev['bus']:02x}:{dev['slot']:02x}.{dev['function']}"
            devices[bdf] = (dev["id"]["vendor"], dev["id"]["device"], dev["class_info"]["class"])
            for bar in dev["regions"]:
                if bar["bar"] >= 6 or bar["address"] <= 0:
                    continue  # Expansion ROM and unassigned BARs are outside this inventory.
                if bar["type"] == "io":
                    kind = "io"
                else:
                    kind = "mem64" if bar.get("mem_type_64") else "mem32"
                bars[bdf, bar["bar"]] = (kind, bar["address"], int(bar.get("prefetch", False)))
            if "pci_bridge" in dev:
                bridge = dev["pci_bridge"]
                numbers = bridge["bus"]
                bridges[bdf] = (numbers["number"], numbers["secondary"], numbers["subordinate"])
                visit(bridge.get("devices", []))

    for bus in buses:
        visit(bus["devices"])
    return devices, bars, bridges


def check_pci_inventory(output, buses):
    expected_devices, expected_bars, expected_bridges = qmp_pci_inventory(buses)
    if re.search(r"^igc:", output, re.M):
        raise RuntimeError("I226-V probe matched an unsupported emulated device")
    found = re.findall(r"^pci: " + PCI_BDF + r" \[([0-9a-f]{4}):([0-9a-f]{4})\] class=([0-9a-f]{6}) ",
                       output, re.M)
    devices = {bdf: (int(vendor, 16), int(device, 16), int(code, 16) >> 8)
               for bdf, vendor, device, code in found}
    if len(found) != len(devices) or devices != expected_devices:
        raise RuntimeError(f"PCI functions differ from QMP: found {devices}, expected {expected_devices}")

    found = re.findall(r"^pci: " + PCI_BDF + r" BAR(\d+) (\w+) addr=0x([0-9a-f]+) prefetch=([01])",
                       output, re.M)
    bars = {(bdf, int(number)): (kind, int(address, 16), int(prefetch))
            for bdf, number, kind, address, prefetch in found if int(address, 16)}
    if bars != expected_bars:
        raise RuntimeError(f"PCI assigned BARs differ from QMP: found {bars}, expected {expected_bars}")

    found = re.findall(r"^pci: " + PCI_BDF + r" bridge primary=([0-9a-f]{2}) secondary=([0-9a-f]{2}) subordinate=([0-9a-f]{2})",
                       output, re.M)
    bridges = {bdf: (int(primary, 16), int(secondary, 16), int(subordinate, 16))
               for bdf, primary, secondary, subordinate in found}
    if len(found) != len(bridges) or bridges != expected_bridges:
        raise RuntimeError(f"PCI bridge topology differs from QMP: found {bridges}, expected {expected_bridges}")

    host = re.search(r"^hwinfo: pci-host\[0\]: ecam seg=0 bus=0\.\.255 \[0x([0-9a-f]+), 0x([0-9a-f]+)\)",
                     output, re.M)
    if not host or "Minux: ACPI MCFG: 1 ECAM windows" not in output:
        raise RuntimeError("missing Q35 MCFG ECAM window")
    start, end = (int(value, 16) for value in host.groups())
    if start % (1 << 20) or end - start != 256 << 20:
        raise RuntimeError("incorrect Q35 ECAM address or size")

    root_port = bridges.get("0000:00:06.0")
    if not root_port or root_port[0] != 0 or not root_port[1]:
        raise RuntimeError("PCIe root port has no configured downstream bus")
    nics = ("0000:00:05.1", f"0000:{root_port[1]:02x}:00.0")
    ethernet = sum(code == 0x0200 for _, _, code in devices.values())
    if ethernet != len(nics) or any(devices.get(nic) != (0x8086, 0x10d3, 0x0200) for nic in nics):
        raise RuntimeError("missing multifunction or downstream Ethernet controller")
    for nic in nics:
        caps = re.search(r"^pci: " + re.escape(nic) + r" caps pm=([0-9a-f]{2}) msi=([0-9a-f]{2}) msix=([0-9a-f]{2}) pcie=([0-9a-f]{2})",
                         output, re.M)
        offsets = [int(value, 16) for value in caps.groups()] if caps else []
        if len(set(offsets)) != 4 or any(offset < 0x40 or offset % 4 for offset in offsets):
            raise RuntimeError(f"missing or invalid PCI capabilities for {nic}")
    if {kind for kind, _, _ in bars.values()} != {"io", "mem32", "mem64"} or not any(
            kind == "mem64" and address > 0xffffffff and prefetch for kind, address, prefetch in bars.values()):
        raise RuntimeError("test topology did not exercise I/O, 32-bit and high prefetchable 64-bit BARs")
    if f"pci: {len(devices)} functions, {len(bridges)} bridges, {ethernet} Ethernet controllers" not in output:
        raise RuntimeError("incorrect PCI enumeration summary")
    print(f"[       OK ] PCIe MCFG/ECAM, bridges, multifunction, BARs and capabilities ({len(devices)} functions, {ethernet} Ethernet)",
          flush=True)


def test_pci(args, log_dir):
    log = log_dir / "pci.log"
    log.write_bytes(b"")
    with tempfile.TemporaryDirectory(prefix="minux-pci-") as directory, (log_dir / "pci-qemu.log").open("wb") as errors:
        command = boot_command(args, "", directory)
        # QMP owns stdio here so the reference inventory comes from the same boot.
        command[command.index("-serial") + 1] = f"file:{log}"
        command.extend([
            "-qmp", "stdio",
            "-device", "pcie-root-port,id=rp1,slot=1,chassis=1,addr=0x6",
            "-device", "virtio-rng-pci,disable-legacy=on,multifunction=on,addr=0x5.0",
            "-netdev", "hubport,id=nic0,hubid=0",
            "-device", "e1000e,netdev=nic0,bus=rp1,addr=0x0",
            "-netdev", "hubport,id=nic1,hubid=1",
            "-device", "e1000e,netdev=nic1,addr=0x5.1",
        ])
        proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=errors, bufsize=0)
        try:
            qmp_request(proc, "qmp_capabilities")
            deadline = time.monotonic() + 30
            while PROMPT not in log.read_bytes():
                if proc.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("PCI test did not reach the Minux shell")
                time.sleep(0.1)
            check_pci_inventory(log.read_text(errors="replace"), qmp_request(proc, "query-pci"))
        except Exception:
            print(log.read_text(errors="replace")[-5000:], flush=True)
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()


def run(args):
    log_dir = args.build_dir / "test-logs" / args.memory
    log_dir.mkdir(parents=True, exist_ok=True)
    timer = f" tick={args.hz} Hz\r\n".encode()
    print(f"[ x86-64 QEMU {args.memory} ]", flush=True)
    with boot(args, "", log_dir) as terminal:
        terminal.wait_for(timer)
        test_shell(terminal, (args.build_dir / "rootfs/init").read_bytes())
    test_boot_config(args, log_dir)
    test_pci(args, log_dir)
    with boot(args, "fault-test", log_dir) as terminal:
        test_fault(terminal)
    for target, marker in (
        ("memory-test", b"Minux: x86 memory selftest passed"),
        ("timer-test", b"Minux: x86 timer selftest passed"),
        ("sched-test", b"Minux: x86 scheduler selftest passed"),
        ("user-test", b"Minux: x86 user-mode selftest passed"),
    ):
        with boot(args, target, log_dir) as terminal:
            if target != "memory-test":
                terminal.wait_for(timer)
            start = terminal.wait_for(marker, timeout=90)
            terminal.wait_for(b"\r\n", start)
            for line in terminal.output.splitlines():
                if line.startswith(b"[       OK ]") or marker in line:
                    print(line.decode(errors="replace"), flush=True)
    print(f"[       OK ] x86-64 QEMU {args.memory} (serial logs: {log_dir})", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--memory", required=True)
    parser.add_argument("--hz", type=int, default=100, help="expected kernel CONFIG_HZ")
    parser.add_argument("--ovmf-vars", type=Path, required=True)
    parser.add_argument("qemu", nargs=argparse.REMAINDER)
    options = parser.parse_args()
    try:
        run(options)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"[  FAILED  ] x86-64 QEMU: {error}\n")
