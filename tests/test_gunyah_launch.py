"""Linux process-supervisor tests, not Gunyah/device or Windows boot tests.

HV_GUNYAH_TEST_EXEC accepts the host ELF machine and HV_GUNYAH_TEST_ROOT
removes geteuid checking only in that explicit test build. Production is also
compiled and tested: it still requires root and an ELF64 AArch64 executable.
No environment variable bypass, su call, module change, or kernel change occurs.
"""
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
DRIVER = r'''
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void finish(int sig) { (void)sig; _exit(42); }
int main(int argc, char **argv) {
    int ignore = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--module-denied")) {
            if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
                prctl(PR_GET_SECCOMP, 0, 0, 0, 0) != 2) return 91;
            errno = 0;
            if (syscall(__NR_finit_module, -1, "", 0) != -1 || errno != EPERM) return 92;
            return 0;
        }
        if (!strcmp(argv[i], "--exit")) return 37;
        if (!strcmp(argv[i], "--crash")) { raise(SIGUSR1); return 1; }
        if (!strcmp(argv[i], "--ignore")) ignore = 1;
    }
    signal(SIGTERM, ignore ? SIG_IGN : finish);
    puts("DRIVER READY"); fflush(stdout);
    for (;;) { struct timespec t = {0, 50000000}; nanosleep(&t, NULL); }
}
'''


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"),
                     "requires Linux process groups, prctl, and cc")
class LaunchTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="gunyah-launch-")
        cls.directory = Path(cls.temp.name)
        cls.helper = cls.directory / "launch"
        cls.production = cls.directory / "production"
        cls.root_checked = cls.directory / "root-checked"
        cls.crosvm = cls.directory / "crosvm"
        cls.source = ROOT / "android/native/gunyah_launch.c"
        flags = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fPIE", "-pie"]
        subprocess.run(flags + [str(cls.source), "-o", str(cls.production)], check=True)
        subprocess.run(flags + ["-DHV_GUNYAH_TEST_EXEC", str(cls.source), "-o", str(cls.root_checked)], check=True)
        subprocess.run(flags + ["-DHV_GUNYAH_TEST_EXEC", "-DHV_GUNYAH_TEST_ROOT",
                               "-DHV_GUNYAH_INIT_SECONDS=1", str(cls.source), "-o", str(cls.helper)], check=True)
        driver = cls.directory / "driver.c"
        driver.write_text(DRIVER)
        subprocess.run(flags + [str(driver), "-o", str(cls.crosvm)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_module_loading_is_denied_after_exec(self):
        process = self.start(["--module-denied"])
        self.grant(process)
        self.assertEqual(process.wait(timeout=4), 0, process.stderr.read().decode())

    def start(self, extra=(), helper=None, args=None):
        # Fixture switches are serial option values; the compiled driver scans
        # them while ignoring the real crosvm run options.
        fixture_args = [item for value in extra for item in ("--serial", value)]
        command = args if args is not None else ["--", str(self.crosvm), "run",
                                                "--hypervisor=gunyah", *fixture_args]
        p = subprocess.Popen([str(helper or self.helper), *command], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(self.cleanup_process, p)
        return p

    @staticmethod
    def cleanup_process(p):
        if p.stdin and not p.stdin.closed:
            p.stdin.close()
        try:
            p.wait(timeout=4)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=2)
        for stream in (p.stdout, p.stderr):
            stream.close()

    def grant(self, p):
        p.stdin.write(b"G")
        p.stdin.flush()

    def ready(self, p):
        # Read bytes directly to avoid BufferedReader read-ahead hiding a line
        # from select when START and DRIVER READY arrive in either order.
        data = b""
        deadline = time.monotonic() + 4
        while b"DRIVER READY\n" not in data or b"WIGUNYAH-LAUNCH 1 START pid=" not in data:
            self.assertLess(time.monotonic(), deadline, data)
            readable, _, _ = select.select([p.stdout], [], [], 0.1)
            if readable:
                block = os.read(p.stdout.fileno(), 4096)
                self.assertTrue(block, data)
                data += block
        marker = data.split(b"WIGUNYAH-LAUNCH 1 START pid=", 1)[1].split(b"\n", 1)[0]
        return int(marker)

    def assert_reaped(self, pid):
        with self.assertRaises(ProcessLookupError):
            os.kill(pid, 0)

    def test_eof_terminates_and_reaps(self):
        p = self.start()
        self.grant(p)
        pid = self.ready(p)
        p.stdin.close()
        self.assertEqual(p.wait(timeout=4), 42)
        self.assert_reaped(pid)
        self.assertIn(b"EXIT stage=crosvm status=42", p.stderr.read())

    def test_each_helper_signal_terminates_and_reaps(self):
        for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            with self.subTest(sig=sig):
                p = self.start()
                self.grant(p)
                pid = self.ready(p)
                p.send_signal(sig)
                self.assertEqual(p.wait(timeout=4), 42)
                self.assert_reaped(pid)

    def test_grace_timeout_escalates_sigkill(self):
        p = self.start(["--ignore"])
        self.grant(p)
        pid = self.ready(p)
        before = time.monotonic()
        p.stdin.close()
        self.assertEqual(p.wait(timeout=5), 128 + signal.SIGKILL)
        self.assertGreaterEqual(time.monotonic() - before, 1.8)
        self.assert_reaped(pid)

    def test_child_exit_and_signal_status_preserved(self):
        for arg, status in (("--exit", 37), ("--crash", 128 + signal.SIGUSR1)):
            with self.subTest(arg=arg):
                p = self.start([arg])
                self.grant(p)
                self.assertEqual(p.wait(timeout=3), status)
                self.assertIn(f"EXIT stage=crosvm status={status}".encode(), p.stderr.read())

    def test_initial_alarm_and_cancellation(self):
        p = self.start()
        self.assertEqual(p.wait(timeout=3), 125)
        self.assertNotIn(b"START", p.stdout.read())
        p = self.start()
        self.grant(p)
        pid = self.ready(p)
        time.sleep(1.2)  # Exceeds test initialization alarm, not a runtime deadline.
        self.assertIsNone(p.poll())
        p.stdin.close()
        self.assertEqual(p.wait(timeout=4), 42)
        self.assert_reaped(pid)

    def test_late_grant_closed_before_su_approval(self):
        # Pipe is already HUP with G still buffered when the helper starts.
        read_fd, write_fd = os.pipe()
        os.write(write_fd, b"G")
        os.close(write_fd)
        with os.fdopen(read_fd, "rb") as lease:
            p = subprocess.run([str(self.helper), "--", str(self.crosvm), "run", "--hypervisor=gunyah"],
                               stdin=lease, capture_output=True, timeout=3)
        self.assertEqual(p.returncode, 125)
        self.assertNotIn(b"START", p.stdout)
        self.assertIn(b"stage=lease", p.stderr)

    def test_invalid_grant(self):
        p = self.start()
        p.stdin.write(b"X")
        p.stdin.flush()
        self.assertEqual(p.wait(timeout=3), 125)
        self.assertNotIn(b"START", p.stdout.read())

    def test_followup_bytes_are_not_commands(self):
        p = self.start()
        self.grant(p)
        pid = self.ready(p)
        p.stdin.write(b"shutdown\nkill\n")
        p.stdin.flush()
        time.sleep(0.15)
        self.assertIsNone(p.poll())
        p.stdin.close()
        self.assertEqual(p.wait(timeout=4), 42)
        self.assert_reaped(pid)

    def test_malformed_argv(self):
        variants = [[], ["--", str(self.crosvm)],
                    ["--", str(self.crosvm), "-accel", "help"],
                    ["--", str(self.crosvm), "-accel", "tcg"],
                    ["--", str(self.crosvm), "run", "--hypervisor=gunyah", "run", "--hypervisor=gunyah"],
                    ["--", str(self.crosvm), "run", "--hypervisor=gunyah", "-machine", "virt,accel=kvm"],
                    ["--", str(self.crosvm), "-accel=gunyah", "x"],
                    ["--", str(self.crosvm), "run", "--hypervisor=gunyah", "x" * 4097],
                    ["--", str(self.crosvm), "run", "--hypervisor=gunyah", *(["x"] * 127)],
                    ["--", str(self.crosvm), "run", "--hypervisor=gunyah", *(["x" * 4096] * 17)]]
        for args in variants:
            with self.subTest(args_length=len(args)):
                p = self.start(args=args)
                self.assertEqual(p.wait(timeout=3), 125)
                self.assertIn(b"stage=argv", p.stderr.read())

    def assert_bad_args(self, tail):
        p = self.start(args=["--", str(self.crosvm), *tail])
        self.assertEqual(p.wait(timeout=3), 125)
        self.assertIn(b"stage=argv", p.stderr.read())
        self.assertNotIn(b"START", p.stdout.read())

    def test_explicit_gunyah_equal_and_pair(self):
        for hypervisor in (["--hypervisor=gunyah"], ["--hypervisor", "gunyah"]):
            with self.subTest(hypervisor=hypervisor):
                p = self.start(args=["--", str(self.crosvm), "run", *hypervisor,
                                     "--serial", "--exit"])
                self.grant(p)
                self.assertEqual(p.wait(timeout=3), 37)
                self.assertIn(b"EXIT stage=crosvm status=37", p.stderr.read())

    def test_hypervisor_is_mandatory_unique_and_gunyah_only(self):
        variants = [["run"], ["run", "--hypervisor"], ["run", "--hypervisor="],
                    ["run", "--hypervisor=gunyah", "--hypervisor", "gunyah"],
                    ["run", "--hypervisor", "gunyah", "--hypervisor=gunyah"]]
        for value in ("kvm", "gzvm", "auto", "tcg", "software", "unknown", "Gunyah"):
            variants.extend((["run", "--hypervisor=" + value],
                             ["run", "--hypervisor", value]))
        for tail in variants:
            with self.subTest(tail=tail):
                self.assert_bad_args(tail)

    def test_qemu_options_rejected(self):
        for option in ("-accel", "--accel", "-accel=gunyah", "--accel=gunyah",
                       "-machine", "-machine=virt,accel=gunyah", "-enable-kvm"):
            with self.subTest(option=option):
                self.assert_bad_args(["run", "--hypervisor=gunyah", option])
        self.assert_bad_args(["-accel", "gunyah"])

    def test_run_only_no_control_help_version_or_unknown_options(self):
        for command in ("stop", "powerbtn", "suspend", "resume", "version", "help",
                        "--help", "--version", "run=gunyah"):
            with self.subTest(command=command):
                self.assert_bad_args([command, "--hypervisor=gunyah"])
        for arg in ("run", "stop", "powerbtn", "help", "version", "--help", "-h",
                    "--version", "-V", "--hypervisor-other=gunyah", "--unknown"):
            with self.subTest(arg=arg):
                self.assert_bad_args(["run", "--hypervisor=gunyah", arg])

    def test_typed_options_allow_literal_paths_and_disable_sandbox(self):
        tail = ["run", "--hypervisor", "gunyah", "--protected-vm-without-firmware",
                "--disable-sandbox", "--no-balloon", "--no-pmu", "--no-rng", "--no-smt",
                "--no-usb", "--mem", "1024", "--cpus=1", "--socket", "/tmp/control.sock",
                "--serial", "type=file,path=/tmp/help-tcg.log,console,earlycon",
                "--block", "path=/tmp/help-tcg-accel=kvm.img,ro=false",
                "--block=path=/tmp/version.img,ro=true", "--simplefb", "width=800,height=600",
                "--vnc-server", "host=127.0.0.1,port=5900,password=help-tcg", "--swiotlb", "64",
                "--serial", "--exit", "/tmp/help-tcg-payload"]
        p = self.start(args=["--", str(self.crosvm), *tail])
        self.grant(p)
        self.assertEqual(p.wait(timeout=3), 37, p.stderr.read().decode())

    def test_option_values_and_limits(self):
        for option in ("--mem", "--cpus", "--socket", "--serial", "--block", "--simplefb", "--vnc-server", "--swiotlb"):
            with self.subTest(option=option):
                self.assert_bad_args(["run", "--hypervisor=gunyah", option])
                self.assert_bad_args(["run", "--hypervisor=gunyah", option + "="])
        for tail in (["--serial", "x" * 4097], ["--no-usb"] * 127,
                     [item for _ in range(17) for item in ("--block", "x" * 4096)]):
            self.assert_bad_args(["run", "--hypervisor=gunyah", *tail])

    def test_fixed_crosvm_basename(self):
        old = self.directory / "qemu-system-aarch64"
        shutil.copyfile(self.crosvm, old)
        old.chmod(0o755)
        p = self.start(args=["--", str(old), "run", "--hypervisor=gunyah"])
        self.assertEqual(p.wait(timeout=3), 125)
        self.assertIn(b"stage=binary", p.stderr.read())

    def test_regular_nofollow_and_actual_elf_validation(self):
        folder = self.directory / "invalid"
        folder.mkdir(exist_ok=True)
        invalid = folder / "crosvm"
        for kind in ("symlink", "script", "truncated", "directory"):
            with self.subTest(kind=kind):
                if kind == "symlink":
                    invalid.symlink_to(self.crosvm)
                elif kind == "directory":
                    invalid.mkdir()
                else:
                    invalid.write_bytes(b"#!/bin/sh\nexit 0\n" if kind == "script" else b"\x7fELF\x02\x01\x01")
                    invalid.chmod(0o755)
                try:
                    p = self.start(args=["--", str(invalid), "run", "--hypervisor=gunyah"])
                    self.assertEqual(p.wait(timeout=3), 125)
                    self.assertIn(b"stage=binary", p.stderr.read())
                finally:
                    invalid.rmdir() if kind == "directory" else invalid.unlink()
        p = self.start(args=["--", "relative/crosvm", "run", "--hypervisor=gunyah"])
        self.assertEqual(p.wait(timeout=3), 125)
        self.assertIn(b"stage=binary", p.stderr.read())

    def test_exec_failure_is_reported_and_reaped(self):
        folder = self.directory / "missing-loader"
        folder.mkdir(exist_ok=True)
        binary = folder / "crosvm"
        subprocess.run(["cc", "-Wl,--dynamic-linker=/nonexistent/wigunyah-test-loader",
                        str(self.directory / "driver.c"), "-o", str(binary)], check=True)
        p = self.start(args=["--", str(binary), "run", "--hypervisor=gunyah"])
        self.grant(p)
        self.assertEqual(p.wait(timeout=3), 126)
        self.assertIn(b"stage=exec", p.stderr.read())
        self.assertNotIn(b"START", p.stdout.read())

    def test_production_has_no_host_elf_bypass(self):
        if os.uname().machine == "aarch64":
            self.skipTest("host ELF is already AArch64")
        p = self.start(helper=self.production)
        self.assertEqual(p.wait(timeout=3), 125)
        expected = b"stage=binary" if os.geteuid() == 0 else b"stage=root"
        self.assertIn(expected, p.stderr.read())

    def test_real_nonroot_requirement(self):
        # Test-root override is absent; production root check is exercised with
        # a host-ELF-enabled binary so no device/architecture prevents the check.
        demote = None
        if os.geteuid() == 0:
            self.directory.chmod(0o755)
            def demote():
                os.setgroups([])
                os.setgid(65534)
                os.setuid(65534)
        p = subprocess.run([str(self.root_checked), "--", str(self.crosvm), "run", "--hypervisor=gunyah"],
                           input=b"G", capture_output=True, preexec_fn=demote, timeout=3)
        self.assertEqual(p.returncode, 125)
        self.assertIn(b"stage=root", p.stderr)

    def test_parent_death_kills_child(self):
        p = self.start()
        self.grant(p)
        pid = self.ready(p)
        p.kill()
        p.wait(timeout=3)
        # Orphan reaping belongs to the host init; allow a zombie but no running
        # root child. Normal lease/signal paths above prove helper-owned reaping.
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            try:
                state = Path(f"/proc/{pid}/stat").read_text().split(") ", 1)[1][0]
            except FileNotFoundError:
                return
            if state == "Z":
                return
            time.sleep(0.05)
        self.fail("PDEATHSIG did not terminate the child")


if __name__ == "__main__":
    unittest.main()
