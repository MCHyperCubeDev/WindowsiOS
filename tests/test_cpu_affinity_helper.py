"""Real Linux procfs/scheduler tests; no su or production root-check bypass.

Run: python3 -m unittest discover -s tests -p test_cpu_affinity_helper.py -v
Unprivileged hosts still compile and check arguments/root rejection. Tests that
apply affinity require the test runner itself to have euid 0 and sched capability.
"""
import errno
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
FIXTURE = r"""
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
static void *worker(void *name) {
    if (prctl(PR_SET_NAME, name, 0, 0, 0)) _exit(2);
    printf("%ld\n", syscall(SYS_gettid));
    fflush(stdout);
    for (;;) pause();
    return 0;
}
int main(int argc, char **argv) {
    pthread_t threads[3];
    if (argc != 4 || prctl(PR_SET_NAME, "fixture ) odd", 0, 0, 0)) return 2;
    for (int i = 0; i < 3; ++i) {
        if (pthread_create(&threads[i], 0, worker, argv[i + 1])) return 2;
        /* Wait for Python to acknowledge each printed TID, preserving name order. */
        if (getchar() != 'N') return 2;
    }
    return getchar() == 'X' ? 0 : 2;
}
"""


def start_ticks(pid, tid=None):
    base = Path(f"/proc/{pid}")
    if tid is not None:
        base = base / "task" / str(tid)
    text = (base / "stat").read_text()
    return int(text[text.rfind(")") + 2:].split()[19])


@unittest.skipUnless(sys.platform.startswith("linux"), "requires real Linux procfs/scheduler")
class CpuAffinityHelperTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if compiler is None:
            raise unittest.SkipTest("requires a C compiler")
        cls.temporary = tempfile.TemporaryDirectory(prefix="wiaffinity-")
        cls.addClassCleanup(cls.temporary.cleanup)
        # The nonroot rejection test must be able to traverse this directory.
        os.chmod(cls.temporary.name, 0o755)
        directory = Path(cls.temporary.name)
        cls.helper = directory / "cpu_affinity_helper"
        cls.fixture_binary = directory / "fixture"
        fixture_source = directory / "fixture.c"
        fixture_source.write_text(FIXTURE)
        common = [compiler, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"]
        subprocess.run(common + ["-fPIE", "-pie", str(ROOT / "android/native/cpu_affinity_helper.c"),
                                 "-o", str(cls.helper)], check=True)
        subprocess.run(common + ["-pthread", str(fixture_source), "-o", str(cls.fixture_binary)],
                       check=True)

    def setUp(self):
        self.fixture = None

    def tearDown(self):
        if self.fixture is not None:
            self.fixture.terminate()
            self.fixture.wait(timeout=5)
            self.fixture.stdin.close()
            self.fixture.stdout.close()

    def target(self, names=("win-vcpu-0", "win-vcpu-63", "ordinary")):
        if self.fixture is not None:
            self.tearDown()
        self.fixture = subprocess.Popen([str(self.fixture_binary), *names], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, text=True)
        tids = []
        for _ in names:
            tids.append(int(self.fixture.stdout.readline()))
            self.fixture.stdin.write("N")
            self.fixture.stdin.flush()
        self.tids = tids
        self.pid = self.fixture.pid
        self.uid = os.getuid()
        allowed = sorted(os.sched_getaffinity(tids[0]))
        self.assertTrue(allowed)
        self.core = allowed[0]
        return self.args()

    def args(self, tids=None):
        args = ["--pid", str(self.pid), "--uid", str(self.uid), "--start", str(start_ticks(self.pid)),
                "--cpus", str(self.core)]
        for tid in self.tids[:1] if tids is None else tids:
            args += ["--thread", f"{tid}:{start_ticks(self.pid, tid)}"]
        return args

    def invoke(self, args, lease=b"G", closed=False, drop_root=False, regular=False):
        options = {}
        if drop_root and os.geteuid() == 0:
            def demote():
                os.setgroups([])
                os.setgid(65534)
                os.setuid(65534)
            options["preexec_fn"] = demote
        descriptor = None
        if regular:
            descriptor = tempfile.TemporaryFile()
            descriptor.write(lease)
            descriptor.seek(0)
            stdin = descriptor
        elif closed:
            reader, writer = os.pipe()
            os.write(writer, lease)
            os.close(writer)
            descriptor = os.fdopen(reader, "rb")
            stdin = descriptor
        else:
            stdin = subprocess.PIPE
        process = subprocess.Popen([str(self.helper), *args], stdin=stdin, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, **options)
        try:
            if stdin == subprocess.PIPE:
                process.stdin.write(lease)
                process.stdin.flush()
            process.wait(timeout=5)
            output = process.stdout.read().decode("ascii")
            errors = process.stderr.read().decode("ascii")
            self.assertEqual(errors, "")
            return process.returncode, output
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            if process.stdin:
                process.stdin.close()
            process.stdout.close()
            process.stderr.close()
            if descriptor is not None:
                descriptor.close()

    def rejected(self, args, stage, **options):
        code, output = self.invoke(args, **options)
        self.assertEqual(code, 1, output)
        self.assertRegex(output, rf"\AWIAFFINITY 1 ERROR stage={stage} errno=[1-9][0-9]* tid=[0-9]+\n\Z")
        self.assertNotIn("DONE", output)
        return output

    def require_root(self):
        if os.geteuid() != 0:
            self.skipTest("actual scheduler applications require root; production check is unchanged")

    def test_strict_arguments_and_overflow(self):
        base = self.target()
        cases = [[], base[:-2], base + ["--bogus", "1"], base + ["--pid", str(self.pid)],
                 base + ["--thread", base[-1]], base + ["--thread", base[-1]] * 64]
        for flag, values in {
            "--pid": ["0", "-1", "+1", "2147483648", "9" * 100, " 1"],
            "--uid": ["-1", "4294967296", "1x", ""],
            "--start": ["0", "18446744073709551616", "1:2"],
            "--cpus": ["", "0,", ",0", "0,,1", "0,0", "-1", "0-1", "1024", "1 2",
                       "9" * 100, "0," * 20000],
            "--thread": ["0:1", "1:0", "-1:1", "2147483648:1", "1:18446744073709551616",
                         "1:1:1", "1", "1:+1", "9" * 100 + ":1"],
        }.items():
            for value in values:
                changed = base.copy()
                changed[changed.index(flag) + 1] = value
                cases.append(changed)
        for args in cases:
            with self.subTest(args=str(args)[:180]):
                # No lease data is needed: validation fails before reading stdin.
                self.rejected(args, "args", lease=b"")

    def test_root_is_mandatory(self):
        self.rejected(self.target(), "root", lease=b"", drop_root=True)

    def test_lease_must_be_live_pipe_with_single_go(self):
        self.require_root()
        args = self.target()
        before = os.sched_getaffinity(self.tids[0])
        for options in ({"closed": True}, {"closed": True, "lease": b""},
                        {"lease": b"X"}, {"lease": b"GG"}, {"regular": True}):
            with self.subTest(options=options):
                self.rejected(args, "lease", **options)
                self.assertEqual(os.sched_getaffinity(self.tids[0]), before)

    def test_caller_cancelled_while_helper_waits_for_go(self):
        self.require_root()
        args = self.target()
        before = os.sched_getaffinity(self.tids[0])
        process = subprocess.Popen([str(self.helper), *args], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            # No G: closing the lease cancels even if root authorization was late.
            process.stdin.close()
            process.wait(timeout=5)
            output = process.stdout.read().decode("ascii")
            self.assertEqual(process.returncode, 1, output)
            self.assertRegex(output, r"\AWIAFFINITY 1 ERROR stage=lease errno=[1-9][0-9]* tid=0\n\Z")
            self.assertEqual(os.sched_getaffinity(self.tids[0]), before)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            process.stdout.close()
            process.stderr.close()

    def test_process_uid_and_start_identity(self):
        self.require_root()
        base = self.target()
        for flag, value in (("--uid", str(self.uid + 1)),
                            ("--start", str(start_ticks(self.pid) + 1))):
            args = base.copy()
            args[args.index(flag) + 1] = value
            self.rejected(args, "process")

    def test_thread_start_and_membership(self):
        self.require_root()
        base = self.target()
        base[-1] = f"{self.tids[0]}:{start_ticks(self.pid, self.tids[0]) + 1}"
        self.rejected(base, "thread")
        base[-1] = f"{os.getpid()}:{start_ticks(os.getpid())}"
        self.rejected(base, "thread")
        self.rejected(self.args([self.tids[2]]), "thread")

    def test_exact_vcpu_names_only(self):
        self.require_root()
        for name in ("Windows-vCPU", "win-vcpu-64", "win-vcpu-00", "win-vcpu-1x",
                     "win-vcpu-", "win-vcpu-+1", "win-vcpu-2 bad"):
            with self.subTest(name=name):
                self.rejected(self.target((name, "win-vcpu-1", "ordinary")), "thread")

    def test_offline_or_nonexistent_cpu_is_rejected(self):
        self.require_root()
        args = self.target()
        online = set()
        for entry in Path("/sys/devices/system/cpu/online").read_text().strip().split(","):
            ends = [int(value) for value in entry.split("-")]
            online.update(range(ends[0], ends[-1] + 1))
        absent = next((cpu for cpu in range(1024) if cpu not in online), None)
        if absent is None:
            self.skipTest("all representable CPUs are online")
        args[args.index("--cpus") + 1] = str(absent)
        output = self.rejected(args, "online")
        self.assertIn(f"errno={errno.ENODEV}", output)

    def test_preflight_failure_applies_no_threads(self):
        self.require_root()
        self.target()
        before = os.sched_getaffinity(self.tids[0])
        self.rejected(self.args([self.tids[0], self.tids[2]]), "thread")
        self.assertEqual(os.sched_getaffinity(self.tids[0]), before)

    def test_two_real_threads_apply_and_report_readback(self):
        self.require_root()
        self.target()
        unchanged = os.sched_getaffinity(self.tids[2])
        main_unchanged = os.sched_getaffinity(self.pid)
        code, output = self.invoke(self.args(self.tids[:2]))
        if "stage=set errno=1 " in output:
            self.skipTest("root host lacks CAP_SYS_NICE for fixture threads")
        self.assertEqual(code, 0, output)
        expected = "".join(f"WIAFFINITY 1 THREAD tid={tid} cpus={self.core} exact=1\n"
                           for tid in self.tids[:2]) + "WIAFFINITY 1 DONE count=2\n"
        self.assertEqual(output, expected)
        for tid in self.tids[:2]:
            self.assertEqual(os.sched_getaffinity(tid), {self.core})
        self.assertEqual(os.sched_getaffinity(self.tids[2]), unchanged)
        self.assertEqual(os.sched_getaffinity(self.pid), main_unchanged)

    def test_cpu_list_readback_is_sorted(self):
        self.require_root()
        args = self.target()
        cpus = sorted(os.sched_getaffinity(self.tids[0]))[:2]
        args[args.index("--cpus") + 1] = ",".join(map(str, reversed(cpus)))
        code, output = self.invoke(args)
        self.assertEqual(code, 0, output)
        actual = os.sched_getaffinity(self.tids[0])
        self.assertEqual(actual, set(cpus))
        self.assertIn("cpus=" + ",".join(map(str, cpus)) + " exact=1\n", output)

    def test_cpuset_intersection_reports_actual_mask(self):
        self.require_root()
        args = self.target()
        # Find an online CPU outside our cgroup's effective cpuset. If one exists,
        # Linux intersects the request and the helper must expose exact=0.
        cpuset = Path("/proc/self/status").read_text()
        match = re.search(r"^Cpus_allowed_list:\s*(.+)$", cpuset, re.M)
        self.assertIsNotNone(match)
        online = set()
        for entry in Path("/sys/devices/system/cpu/online").read_text().strip().split(","):
            ends = [int(value) for value in entry.split("-")]
            online.update(range(ends[0], ends[-1] + 1))
        # sched_getaffinity can be smaller than the cgroup; determine actual
        # clipping by a genuine request and compare the returned mask verbatim.
        outside = sorted(online - os.sched_getaffinity(self.tids[0]))
        if not outside:
            self.skipTest("host exposes no online CPU outside inherited affinity")
        requested = {self.core, outside[0]}
        args[args.index("--cpus") + 1] = ",".join(map(str, sorted(requested)))
        code, output = self.invoke(args)
        self.assertEqual(code, 0, output)
        actual = os.sched_getaffinity(self.tids[0])
        self.assertTrue(actual)
        self.assertLessEqual(actual, requested)
        expected = ",".join(map(str, sorted(actual)))
        self.assertIn(f"cpus={expected} exact={int(actual == requested)}\n", output)


if __name__ == "__main__":
    unittest.main(verbosity=2)
