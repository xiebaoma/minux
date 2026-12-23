"""Mac peer for the I226-V raw Ethernet selftest (arch/x86_64/tests/igc.c)."""

import argparse
from contextlib import contextmanager
import ctypes as C
import ctypes.util
from datetime import datetime
from enum import IntEnum
import os
from pathlib import Path
import re
import select
import signal
import struct
import subprocess
import sys
import time


ETHERTYPE = 0x88B5
VERSION = 1
HEADER = struct.Struct("!6s6sH4sBBIH")
BROADCAST = b"\xff" * 6
MIN_FRAME = 60
MAX_FRAME = 1514
SHORT_FRAME = 42
RING_COUNT = 64
WINDOW = 32
STREAM_FRAMES = 16 * WINDOW
FULL_ROUNDS = 4
LINK_FRAME = 128
IO_TIMEOUT = 10
LINK_TIMEOUT = 280  # unplug, replug and reconnect handshake deadlines combined
CAPTURE_FILTER = f"ether proto 0x{ETHERTYPE:04x}"


class Kind(IntEnum):
    HELLO = 1
    HELLO_ACK = 2
    SINGLE_TX = 3
    SINGLE_RX = 4
    STREAM_TX = 5
    STREAM_RX = 6
    FULL_TX = 7
    FULL_RX = 8
    LINK_ARM = 9
    LINK_ACK = 10
    LINK_PROBE = 11
    LINK_BEACON = 12
    LINK_BEACON_ACK = 13
    RECOVER_TX = 14
    RECOVER_RX = 15
    DONE = 16


def make_frame(dst, src, kind, seq, length, payload_end=None):
    if payload_end is None:
        payload_end = length
    header = HEADER.pack(dst, src, ETHERTYPE, b"MIGC", VERSION, kind, seq, length)
    payload = bytes((kind * 17 + seq * 31 + i * 13) & 0xFF
                    for i in range(HEADER.size, payload_end))
    return header + payload + bytes(length - payload_end)


def data_length(kind, seq):
    sizes = (MIN_FRAME, 64, 127, 256, 512, 1024, MAX_FRAME)
    return sizes[(seq + kind) % len(sizes)]


def verify_frame(frame, dst, src, kind, seq, length, payload_end=None):
    expected = make_frame(dst, src, kind, seq, length, payload_end)
    if len(frame) != len(expected):
        raise RuntimeError(f"{kind.name} seq={seq}: length {len(frame)}, expected {len(expected)}")
    if frame != expected:
        offset = next(i for i, (actual, wanted) in enumerate(zip(frame, expected)) if actual != wanted)
        raise RuntimeError(f"{kind.name} seq={seq}: byte {offset} is {frame[offset]:02x}, "
                           f"expected {expected[offset]:02x}")


def parse_mac(value):
    if not re.fullmatch(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", value):
        raise argparse.ArgumentTypeError(f"invalid MAC address: {value}")
    address = bytes.fromhex(value.replace(":", ""))
    if address[0] & 1 or address == bytes(6):
        raise argparse.ArgumentTypeError(f"expected a unicast MAC address: {value}")
    return address


def interface_mac(interface):
    result = subprocess.run(["/sbin/ifconfig", interface], capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or f"ifconfig failed for {interface}")
    match = re.search(r"^\s*ether\s+([0-9a-fA-F:]+)\b", result.stdout, re.MULTILINE)
    if not match:
        raise RuntimeError(f"{interface} has no Ethernet MAC address")
    return parse_mac(match.group(1))


class PacketHeader(C.Structure):
    # On macOS LP64, struct timeval occupies 16 bytes including alignment.
    _fields_ = [("timestamp", C.c_long * 2), ("caplen", C.c_uint32), ("length", C.c_uint32)]


class BpfProgram(C.Structure):
    _fields_ = [("length", C.c_uint), ("instructions", C.c_void_p)]


def pcap_library():
    name = C.util.find_library("pcap")
    if not name:
        raise RuntimeError("system libpcap is unavailable")
    lib = C.CDLL(name)
    signatures = {
        "pcap_create": (C.c_void_p, C.c_char_p, C.c_char_p),
        "pcap_open_offline": (C.c_void_p, C.c_char_p, C.c_char_p),
        "pcap_set_snaplen": (C.c_int, C.c_void_p, C.c_int),
        "pcap_set_promisc": (C.c_int, C.c_void_p, C.c_int),
        "pcap_set_timeout": (C.c_int, C.c_void_p, C.c_int),
        "pcap_set_immediate_mode": (C.c_int, C.c_void_p, C.c_int),
        "pcap_activate": (C.c_int, C.c_void_p),
        "pcap_datalink": (C.c_int, C.c_void_p),
        "pcap_setnonblock": (C.c_int, C.c_void_p, C.c_int, C.c_char_p),
        "pcap_compile": (C.c_int, C.c_void_p, C.POINTER(BpfProgram), C.c_char_p, C.c_int, C.c_uint32),
        "pcap_setfilter": (C.c_int, C.c_void_p, C.POINTER(BpfProgram)),
        "pcap_freecode": (None, C.POINTER(BpfProgram)),
        "pcap_next_ex": (C.c_int, C.c_void_p, C.POINTER(C.POINTER(PacketHeader)), C.POINTER(C.POINTER(C.c_ubyte))),
        "pcap_inject": (C.c_int, C.c_void_p, C.c_void_p, C.c_size_t),
        "pcap_geterr": (C.c_char_p, C.c_void_p),
        "pcap_close": (None, C.c_void_p),
    }
    for name, (restype, *argtypes) in signatures.items():
        function = getattr(lib, name)
        function.restype = restype
        function.argtypes = argtypes
    return lib


class EthernetPort:
    """Capture and inject raw Ethernet frames using the system libpcap."""

    def __init__(self, interface, mac):
        self.lib = lib = pcap_library()
        self.mac = mac
        self.evidence = set()
        errbuf = C.create_string_buffer(256)
        self.handle = lib.pcap_create(interface.encode(), errbuf)
        if not self.handle:
            raise RuntimeError(f"pcap_create: {errbuf.value.decode(errors='replace')}")
        try:
            for option, value in ((lib.pcap_set_snaplen, 65535), (lib.pcap_set_promisc, 0),
                                  (lib.pcap_set_timeout, 1), (lib.pcap_set_immediate_mode, 1)):
                if option(self.handle, value) != 0:
                    self.error(option.__name__)
            status = lib.pcap_activate(self.handle)
            if status < 0:
                self.error("pcap_activate")
            if status > 0:
                print(f"pcap_activate warning: {lib.pcap_geterr(self.handle).decode(errors='replace')}", flush=True)
            if lib.pcap_datalink(self.handle) != 1:  # DLT_EN10MB
                raise RuntimeError(f"{interface} does not expose Ethernet headers")
            if lib.pcap_setnonblock(self.handle, 1, errbuf) != 0:
                raise RuntimeError(f"pcap_setnonblock: {errbuf.value.decode(errors='replace')}")
            program = BpfProgram()
            if lib.pcap_compile(self.handle, C.byref(program), CAPTURE_FILTER.encode(), 1, 0xFFFFFFFF) != 0:
                self.error("pcap_compile")
            try:
                if lib.pcap_setfilter(self.handle, C.byref(program)) != 0:
                    self.error("pcap_setfilter")
            finally:
                lib.pcap_freecode(C.byref(program))
        except BaseException:
            lib.pcap_close(self.handle)
            raise

    def error(self, operation):
        raise RuntimeError(f"{operation}: {self.lib.pcap_geterr(self.handle).decode(errors='replace')}")

    def send(self, frame):
        data = C.create_string_buffer(frame)
        sent = self.lib.pcap_inject(self.handle, data, len(frame))
        if sent < 0:
            self.error("pcap_inject")
        if sent != len(frame):
            raise RuntimeError(f"pcap_inject wrote {sent}/{len(frame)} bytes")
        self.evidence.add(frame)

    def receive(self, deadline):
        header = C.POINTER(PacketHeader)()
        packet = C.POINTER(C.c_ubyte)()
        while time.monotonic() < deadline:
            result = self.lib.pcap_next_ex(self.handle, C.byref(header), C.byref(packet))
            if result == 0:
                time.sleep(0.001)
                continue
            if result != 1:
                self.error("pcap_next_ex")
            if header.contents.caplen != header.contents.length:
                raise RuntimeError("libpcap returned a truncated test frame")
            frame = C.string_at(packet, header.contents.caplen)
            if frame[6:12] != self.mac:
                if len(frame) >= HEADER.size and frame[19] != Kind.LINK_PROBE:
                    self.evidence.add(frame)
                return frame
        return None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.lib.pcap_close(self.handle)


@contextmanager
def capture_pcap(interface, path):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        raise RuntimeError(f"PCAP already exists: {path}")
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    command = ["tcpdump", "-i", interface, "-p", "-n", "-Q", "inout", "--immediate-mode",
               "-s", "0", "-U", "-w", str(path), CAPTURE_FILTER]
    proc = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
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
        # Give tcpdump time to read the final frame before flushing the file.
        time.sleep(0.1)
    finally:
        running = proc.poll() is None
        if running:
            proc.send_signal(signal.SIGINT)
        try:
            _, stderr = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            _, stderr = proc.communicate()
        output = (startup + stderr).decode(errors="replace").strip()
        if output:
            print(output, flush=True)
    if not running or proc.returncode:
        raise RuntimeError(f"tcpdump failed (exit {proc.returncode})")
    if not path.is_file() or path.stat().st_size <= 24:
        raise RuntimeError(f"tcpdump saved no packets in {path}")


def verify_pcap(path, evidence):
    """Check that the saved TX/RX evidence contains the complete test frames."""
    if not evidence:
        raise RuntimeError("no captured test frame evidence")
    lib = pcap_library()
    errbuf = C.create_string_buffer(256)
    handle = lib.pcap_open_offline(os.fsencode(path), errbuf)
    if not handle:
        raise RuntimeError(f"pcap_open_offline: {errbuf.value.decode(errors='replace')}")
    remaining = set(evidence)
    try:
        if lib.pcap_datalink(handle) != 1:
            raise RuntimeError("PCAP does not contain raw Ethernet headers")
        header = C.POINTER(PacketHeader)()
        packet = C.POINTER(C.c_ubyte)()
        while True:
            result = lib.pcap_next_ex(handle, C.byref(header), C.byref(packet))
            if result == -2:  # end of file
                break
            if result != 1:
                raise RuntimeError(f"read PCAP: {lib.pcap_geterr(handle).decode(errors='replace')}")
            if header.contents.caplen == header.contents.length:
                remaining.discard(C.string_at(packet, header.contents.caplen))
    finally:
        lib.pcap_close(handle)
    if remaining:
        frame = min(remaining, key=lambda f: f[19:24])
        raise RuntimeError(f"PCAP missing {len(remaining)} test frames, first {Kind(frame[19]).name} "
                           f"seq={int.from_bytes(frame[20:24], 'big')} src={frame[6:12].hex(':')}")
    print(f"[       OK ] PCAP contains {len(evidence)} verified control and data frames", flush=True)


class PeerTest:
    def __init__(self, port, mac, target=None):
        self.port = port
        self.mac = mac
        self.target = target

    def send(self, kind, seq, length):
        self.port.send(make_frame(self.target, self.mac, kind, seq, length))

    def read(self, deadline, description):
        frame = self.port.receive(deadline)
        if frame is None:
            raise RuntimeError(f"timed out waiting for {description}")
        return frame

    def discover(self, timeout):
        print("[ RUN      ] Mac waiting for Minux discovery", flush=True)
        deadline = time.monotonic() + timeout
        while True:
            frame = self.read(deadline, "Minux HELLO (check the connected I226-V port)")
            source = frame[6:12]
            if self.target is not None and source != self.target:
                continue
            if len(source) != 6 or source[0] & 1 or source == bytes(6) or source == self.mac:
                raise RuntimeError("invalid Minux discovery MAC address")
            verify_frame(frame, BROADCAST, source, Kind.HELLO, 0, MIN_FRAME)
            self.target = source
            self.send(Kind.HELLO_ACK, 0, MIN_FRAME)
            print(f"[       OK ] Mac peer {source.hex(':')}", flush=True)
            return

    def expect(self, kind, seq, length, deadline, payload_end=None):
        while True:
            frame = self.read(deadline, f"{kind.name} seq={seq}")
            # The kernel retries discovery until it receives the corresponding ACK.
            if len(frame) >= HEADER.size and kind == Kind.SINGLE_TX and frame[19] == Kind.HELLO:
                verify_frame(frame, BROADCAST, self.target, Kind.HELLO, 0, MIN_FRAME)
                self.send(Kind.HELLO_ACK, 0, MIN_FRAME)
                continue
            if len(frame) >= HEADER.size and kind == Kind.RECOVER_TX and frame[19] == Kind.LINK_BEACON:
                verify_frame(frame, self.mac, self.target, Kind.LINK_BEACON, 0, MIN_FRAME)
                self.send(Kind.LINK_BEACON_ACK, 0, MIN_FRAME)
                continue
            verify_frame(frame, self.mac, self.target, kind, seq, length, payload_end)
            return

    def single(self):
        self.expect(Kind.SINGLE_TX, 0, MIN_FRAME, time.monotonic() + IO_TIMEOUT, SHORT_FRAME)
        self.send(Kind.SINGLE_RX, 0, MAX_FRAME)
        print("[       OK ] Mac single frame, zero padding, maximum-length reply", flush=True)

    def stream(self):
        for start in range(0, STREAM_FRAMES, WINDOW):
            deadline = time.monotonic() + IO_TIMEOUT
            for seq in range(start, start + WINDOW):
                self.expect(Kind.STREAM_TX, seq, data_length(Kind.STREAM_TX, seq), deadline)
                self.send(Kind.STREAM_RX, seq, data_length(Kind.STREAM_RX, seq))
        print(f"[       OK ] Mac continuous {STREAM_FRAMES} frames in each direction", flush=True)

    def queue_full(self):
        for round_index in range(FULL_ROUNDS):
            deadline = time.monotonic() + IO_TIMEOUT
            for seq in range(round_index * RING_COUNT, (round_index + 1) * RING_COUNT):
                self.expect(Kind.FULL_TX, seq, data_length(Kind.FULL_TX, seq), deadline)
            for seq in range(round_index * WINDOW, (round_index + 1) * WINDOW):
                self.send(Kind.FULL_RX, seq, data_length(Kind.FULL_RX, seq))
            print(f"[       OK ] Mac full ring round {round_index + 1}/{FULL_ROUNDS} "
                  f"verified {RING_COUNT} from Minux, sent {WINDOW}", flush=True)

    def link_recovery(self):
        self.expect(Kind.LINK_ARM, 0, MIN_FRAME, time.monotonic() + IO_TIMEOUT)
        self.send(Kind.LINK_ACK, 0, MIN_FRAME)
        print("Unplug the Ethernet cable when COM1 says UNPLUG. Keep the USB Ethernet adapter connected.", flush=True)
        print("Wait for COM1 to confirm link down and say RECONNECT, then plug the cable back in.", flush=True)
        deadline = time.monotonic() + LINK_TIMEOUT
        last_seq = -1
        probes = 0
        while True:
            frame = self.read(deadline, "Minux reconnect beacon")
            if len(frame) >= HEADER.size and frame[19] == Kind.LINK_PROBE:
                seq = int.from_bytes(frame[20:24], "big")
                verify_frame(frame, self.mac, self.target, Kind.LINK_PROBE, seq, LINK_FRAME)
                # Loss during the physical disconnect is expected, reordering is not.
                if seq <= last_seq:
                    raise RuntimeError(f"out-of-order link probe {seq} after {last_seq}")
                last_seq = seq
                probes += 1
                continue
            verify_frame(frame, self.mac, self.target, Kind.LINK_BEACON, 0, MIN_FRAME)
            self.send(Kind.LINK_BEACON_ACK, 0, MIN_FRAME)
            break
        self.expect(Kind.RECOVER_TX, 0, MAX_FRAME, time.monotonic() + IO_TIMEOUT)
        self.send(Kind.RECOVER_RX, 0, MIN_FRAME)
        print(f"[       OK ] Mac reconnect exchange, {probes} link probes verified", flush=True)

    def run(self, boot_timeout):
        self.discover(boot_timeout)
        self.single()
        self.stream()
        self.queue_full()
        self.link_recovery()
        self.expect(Kind.DONE, 0, MIN_FRAME, time.monotonic() + IO_TIMEOUT)
        print("[       OK ] Mac received Minux final confirmation", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interface", required=True, help="Mac Ethernet interface, e.g. en5")
    parser.add_argument("--target-mac", type=parse_mac, help="expected Minux MAC (default: discover)")
    parser.add_argument("--pcap", type=Path, help="output PCAP file (default: timestamped test log)")
    parser.add_argument("--boot-timeout", type=int, default=180, help="seconds to wait for Minux HELLO")
    args = parser.parse_args()
    if args.boot_timeout <= 0:
        parser.error("--boot-timeout must be positive")
    path = args.pcap or (Path("build-x86_64/test-logs/g31xc-n100") /
                         f"igc-test-{datetime.now():%Y%m%d-%H%M%S}-{os.getpid()}.pcap")
    try:
        mac = interface_mac(args.interface)
        print(f"Mac {args.interface} MAC={mac.hex(':')} PCAP={path}", flush=True)
        with capture_pcap(args.interface, path), EthernetPort(args.interface, mac) as port:
            test = PeerTest(port, mac, args.target_mac)
            test.run(args.boot_timeout)
            # Discovery can ignore other stations. Require evidence for the selected pair.
            evidence = {frame for frame in port.evidence if frame[6:12] in (mac, test.target)}
        verify_pcap(path, evidence)
    except KeyboardInterrupt:
        print(f"[  FAILED  ] Mac test interrupted, PCAP={path}", file=sys.stderr, flush=True)
        return 130
    except (OSError, RuntimeError, argparse.ArgumentTypeError) as exc:
        print(f"[  FAILED  ] Mac igc test: {exc}, PCAP={path}", file=sys.stderr, flush=True)
        return 1
    print(f"Mac igc selftest passed, PCAP={path}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
