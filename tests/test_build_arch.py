"""Exercise architecture selection without compiling a second set of images."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def run_make(*options, goal="run", check=True, dry_run=False):
    # Exercise the defaults even when the parent was invoked with ARCH, TEST or CONFIG_HZ.
    env = os.environ.copy()
    for name in ("ARCH", "TEST", "CONFIG_HZ", "DISK", "NET", "PCAP", "UDP_PORT", "MAKEFLAGS", "MFLAGS",
                 "GNUMAKEFLAGS", "MAKEOVERRIDES"):
        env.pop(name, None)
    return subprocess.run(
        [env.get("MAKE", "make"), *(["-Bn"] if dry_run else []), "--no-print-directory", *options, goal],
        env=env, capture_output=True, text=True, check=check,
    )


def plan(*options, **kwargs):
    return run_make(*options, dry_run=True, **kwargs)


class BuildSelectionTest(unittest.TestCase):
    def test_default_matches_riscv(self):
        default = plan().stdout
        self.assertEqual(default, plan("ARCH=riscv").stdout)
        self.assertIn("-kernel build/minux.elf", default)
        self.assertNotIn("-DCONFIG_SELFTEST", default)
        self.assertNotIn("tests/runner.c", default)

    def test_x86_64_builds_loader_and_kernel(self):
        build = plan("ARCH=x86_64", goal="all").stdout
        self.assertIn("--target=x86_64-pc-windows-msvc", build)
        self.assertIn("/subsystem:efi_application", build)
        self.assertIn("build-x86_64/BOOTX64.EFI", build)
        self.assertIn("--target=x86_64-unknown-none-elf", build)
        self.assertIn("build-x86_64/minux.elf", build)
        self.assertIn("build-x86_64/user/init.elf", build)
        self.assertIn("build-x86_64/rootfs/bin/sh", build)
        self.assertIn("build-x86_64/initramfs.cpio", build)
        self.assertIn("mm/buddy.c", build)
        self.assertIn("mm/slab.c", build)
        self.assertIn('"init/main.c"', build)
        self.assertIn('"kernel/hwinfo.c"', build)
        self.assertIn('"net/device.c"', build)
        self.assertIn("::/EFI/BOOT/MINUX.ELF", build)
        self.assertNotIn("-DCONFIG_SELFTEST", build)
        self.assertNotIn("CONFIG_X86_USER_TEST", build)
        self.assertNotIn("user_init_probe.c", build)
        self.assertNotIn("arch/riscv/", build)

    def test_x86_64_can_still_build_the_standalone_probe(self):
        build = plan("ARCH=x86_64", goal="probe").stdout
        self.assertIn("arch/x86_64/uefi/probe.c", build)
        self.assertIn("build-x86_64/probe/BOOTX64.EFI", build)
        self.assertNotIn("minux.elf", build)

    def test_x86_64_runs_fat32_uefi_image(self):
        launch = plan("ARCH=x86_64").stdout
        self.assertIn("build-x86_64/boot-fat32.img", launch)
        self.assertIn("-C -F", launch)
        self.assertIn("::/EFI/BOOT/BOOTX64.EFI", launch)
        self.assertIn("-machine q35 -accel tcg", launch)
        self.assertIn("if=pflash,format=raw,readonly=on", launch)
        self.assertIn("ovmf-vars.XXXXXX", launch)
        self.assertIn("-device usb-storage,drive=boot,bootindex=1", launch)
        self.assertNotIn("-kernel ", launch)

    def test_x86_64_page_fault_probe_is_isolated(self):
        normal = plan("ARCH=x86_64").stdout
        fault = plan("ARCH=x86_64", goal="run-fault-test").stdout
        self.assertIn("arch/x86_64/trap_entry.S", normal)
        self.assertNotIn("CONFIG_X86_PAGE_FAULT_TEST", normal)
        self.assertNotIn("page_fault.o", normal)
        self.assertNotIn("arch/x86_64/tests/start.c", normal)
        self.assertIn("CONFIG_X86_PAGE_FAULT_TEST", fault)
        self.assertIn("-DCONFIG_SELFTEST", fault)
        self.assertIn('"init/main.c"', fault)
        self.assertIn("arch/x86_64/tests/start.c", fault)
        self.assertIn("build-x86_64/fault-test/minux.elf", fault)
        self.assertIn("build-x86_64/fault-test/boot-fat32.img", fault)
        self.assertNotIn('"build-x86_64/minux.elf"', fault)
        self.assertNotIn('"build-x86_64/boot-fat32.img"', fault)

    def test_x86_64_memory_test_uses_separate_image(self):
        normal = plan("ARCH=x86_64").stdout
        memory = plan("ARCH=x86_64", goal="run-memory-test").stdout
        self.assertNotIn("CONFIG_X86_MEMORY_TEST", normal)
        self.assertNotIn("tests/test_buddy.c", normal)
        self.assertIn("CONFIG_X86_MEMORY_TEST", memory)
        self.assertIn("tests/test_buddy.c", memory)
        self.assertIn("tests/test_slab.c", memory)
        self.assertIn("build-x86_64/memory-test/boot-fat32.img", memory)
        self.assertNotIn("CONFIG_X86_PAGE_FAULT_TEST", memory)
        self.assertNotIn('"build-x86_64/minux.elf"', memory)

    def test_x86_64_user_test_uses_separate_image(self):
        normal = plan("ARCH=x86_64").stdout
        user = plan("ARCH=x86_64", goal="run-user-test").stdout
        self.assertNotIn("CONFIG_X86_USER_TEST", normal)
        self.assertNotIn("arch/x86_64/tests/user_mode.c", normal)
        self.assertNotIn("arch/x86_64/tests/user_c_probe.c", normal)
        self.assertIn("CONFIG_X86_USER_TEST", user)
        self.assertIn("arch/x86_64/tests/user_mode.c", user)
        self.assertIn("arch/x86_64/tests/user_c_probe.c", user)
        self.assertIn("arch/x86_64/tests/user_init_probe.c", user)
        self.assertIn("build-x86_64/user-test/rootfs/test/mmap", user)
        self.assertIn("build-x86_64/user-test/c_probe.elf", user)
        self.assertIn("build-x86_64/user-test/initramfs.cpio", user)
        self.assertIn("build-x86_64/user-test/minux.elf", user)
        self.assertIn("build-x86_64/user-test/boot-fat32.img", user)
        self.assertNotIn("CONFIG_X86_MEMORY_TEST", user)
        self.assertNotIn("CONFIG_X86_PAGE_FAULT_TEST", user)
        self.assertNotIn('"build-x86_64/minux.elf"', user)
        self.assertNotIn('"build-x86_64/boot-fat32.img"', user)

    def test_x86_64_qemu_regression_builds_both_kinds_of_images(self):
        test = plan("ARCH=x86_64", goal="test").stdout
        self.assertIn("tests/test_qemu_x86.py", test)
        self.assertIn("build-x86_64/boot-fat32.img", test)
        for suite in ("fault-test", "memory-test", "timer-test", "sched-test", "user-test"):
            self.assertIn(f"build-x86_64/{suite}/boot-fat32.img", test)

    def test_arch_suites_and_probes_only_join_selftest_kernel(self):
        release = plan("ARCH=riscv").stdout
        selftest = plan("ARCH=riscv", "TEST=1").stdout
        self.assertIn("-kernel build/test/minux.elf", selftest)
        self.assertIn("-DCONFIG_SELFTEST", selftest)
        self.assertIn("tests/runner.c", selftest)
        for name in ("test_hwinfo_riscv", "test_sv39", "sv39_probe", "user_probe",
                     "user_fault_probe", "user_wait_probe"):
            obj = f"arch/riscv/tests/{name}.o"
            self.assertNotIn(obj, release)
            self.assertIn(f"build/test/{obj}", selftest)

    def test_riscv_disk_child_is_selftest_only(self):
        normal = plan("ARCH=riscv").stdout
        debug = plan("ARCH=riscv", goal="debug").stdout
        diskless = plan("ARCH=riscv", "DISK=").stdout
        selftest = plan("ARCH=riscv", "TEST=1").stdout
        for attached in (normal, debug):
            self.assertIn('-drive if=none,id=vd0,format=raw,file="build/mxfs.img"', attached)
            self.assertIn("-device virtio-blk-device,drive=vd0", attached)
            self.assertIn('tools/mkblankdisk.py --size-mib 64 "build/mxfs.img.tmp"', attached)
            self.assertIn('build/mkfs.mxfs "build/mxfs.img.tmp"', attached)
        for build in (diskless, selftest, plan(goal="all").stdout):
            self.assertNotIn("virtio-blk-device", build)
        self.assertIn(" -c user/init.S ", normal)
        self.assertIn(" -c tests/user/init.S ", selftest)
        self.assertIn("tests/mktestfs.py build/test/testfs.cpio build/test/tests/user/child.elf", selftest)
        for path in ("tests/user/child.S", "testfs.cpio"):
            self.assertNotIn(path, normal)
            self.assertIn(path, selftest)

    def test_riscv_blank_disk(self):
        with tempfile.TemporaryDirectory() as directory:
            disk = Path(directory) / "blank disk,1.img"
            create = [sys.executable, "tools/mkblankdisk.py", "--size-mib", "1", disk]
            subprocess.run(create, check=True)
            self.assertEqual(disk.read_bytes(), bytes(1024 * 1024))
            attached = plan(f"DISK={disk}").stdout
            self.assertIn(f'-drive if=none,id=vd0,format=raw,file="{directory}/blank disk,,1.img"', attached)
            self.assertNotIn("build/mxfs.img", attached)

            disk.write_bytes(b"keep")
            self.assertNotEqual(subprocess.run(create, capture_output=True).returncode, 0)
            self.assertEqual(disk.read_bytes(), b"keep")

    def test_unknown_arch_is_rejected(self):
        result = plan("ARCH=missing-arch", check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Unsupported ARCH 'missing-arch'", result.stderr)

    def test_config_hz_updates_the_kernel_configuration(self):
        with tempfile.TemporaryDirectory() as directory:
            for arch in ("riscv", "x86_64"):
                with self.subTest(arch=arch):
                    build = Path(directory) / arch
                    header = build / "include/generated/autoconf.h"
                    options = (f"ARCH={arch}", f"ARCH_BUILD_DIR={build}")

                    run_make(*options, goal=str(header))
                    self.assertEqual(header.read_text(), "#define CONFIG_HZ 100U\n")
                    mtime = header.stat().st_mtime_ns
                    run_make(*options, goal=str(header))
                    self.assertEqual(header.stat().st_mtime_ns, mtime)

                    run_make(*options, "CONFIG_HZ=250", goal=str(header))
                    self.assertEqual(header.read_text(), "#define CONFIG_HZ 250U\n")
                    run_make(*options, goal=str(header))
                    self.assertEqual(header.read_text(), "#define CONFIG_HZ 100U\n")

                    result = run_make(*options, "CONFIG_HZ=0", goal=str(header), check=False)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("CONFIG_HZ must be an integer from 1 to 1000", result.stderr)
                    self.assertEqual(header.read_text(), "#define CONFIG_HZ 100U\n")

    def test_network_and_pcap_flags(self):
        plain = plan().stdout
        self.assertNotIn("-netdev user,id=minux-net", plain)
        self.assertNotIn("filter-dump", plain)
        net_only = plan("NET=1").stdout
        self.assertIn("-netdev user,id=minux-net", net_only)
        self.assertNotIn("filter-dump", net_only)
        pcap_only = plan("PCAP=build/cap,1/eth0.pcap").stdout
        self.assertIn("-netdev user,id=minux-net", pcap_only)
        self.assertIn('-object filter-dump,id=minux-pcap,netdev=minux-net,file="build/cap,,1/eth0.pcap"', pcap_only)
        self.assertIn('mkdir -p "build/cap,1/"', pcap_only)
        self.assertNotIn("hostfwd=", net_only)
        forward = plan("UDP_PORT=42001").stdout
        self.assertIn("-netdev user,id=minux-net,hostfwd=udp:127.0.0.1:42001-10.0.2.15:42001", forward)


if __name__ == "__main__":
    unittest.main()
