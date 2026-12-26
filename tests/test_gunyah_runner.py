"""Linux-only CLI validation with explicit host mocks, never a device test.

Builds the production CLI and a source-included harness. The harness supplies
root/kernel identity and Gunyah operations, records device-open attempts, and
protects lent RAM with PROT_NONE to catch accidental access during teardown.
"""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HARNESS = r'''
#define main runner_main
#define geteuid mock_geteuid
#define uname mock_uname
#define open mock_open
#define hv_gunyah_memory_open mock_memory_open
#define hv_gunyah_memory_close mock_memory_close
#define hv_gunyah_create_from_device mock_create
#define hv_gunyah_lend_memory mock_lend
#define hv_gunyah_set_dtb mock_dtb
#define hv_gunyah_add_vcpu mock_vcpu
#define hv_gunyah_start mock_start
#define hv_gunyah_run mock_run
#define hv_gunyah_destroy mock_destroy
#include RUNNER_SOURCE
#undef main
#undef open
#include <sys/mman.h>
extern int open(const char *, int, ...);
static void *ram;
static size_t ram_size;
static int lent;
uid_t mock_geteuid(void) { return getenv("MOCK_NONROOT") ? 1000 : 0; }
int mock_uname(struct utsname *u) {
    memset(u, 0, sizeof(*u));
    snprintf(u->release, sizeof(u->release), "%s", getenv("MOCK_KERNEL") ? getenv("MOCK_KERNEL") : "6.1.100-test");
    return 0;
}
int mock_open(const char *p, int flags, ...) {
    if (!strcmp(p, "/dev/gunyah")) {
        fputs("MOCK_DEVICE_OPEN\n", stderr);
        if (!getenv("MOCK_DEVICE")) { errno = ENODEV; return -1; }
        return open("/dev/null", O_RDWR | O_CLOEXEC);
    }
    return open(p, flags);
}
int mock_memory_open(HvGunyahMemory *m, size_t size, int lock,
                     HvGunyahMemoryProgress progress, void *opaque) {
    (void)progress; (void)opaque;
    if (!lock) abort();
    ram = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ram == MAP_FAILED) return -1;
    ram_size = size;
    m->address = ram; m->size = size; m->fd = -1;
    return 0;
}
void mock_memory_close(HvGunyahMemory *m) {
    if (lent) abort();
    if (m->size) munmap(m->address, m->size);
}
int mock_create(HvGunyah *vm, int device) {
    close(device); vm->initialized = 1; return 0;
}
int mock_lend(HvGunyah *vm, uint32_t label, uint32_t flags,
              uint64_t base, uint64_t size, void *p) {
    (void)vm;
    if (label || flags != 7 || base != RUN_BASE || size != ram_size || p != ram) abort();
    if (((unsigned char *)p)[0] != 0x41 ||
        be32((unsigned char *)p + DEFAULT_DTB_OFFSET) != 0xd00dfeed) abort();
    if (mprotect(p, size, PROT_NONE)) abort();
    lent = 1;
    return 0;
}
int mock_dtb(HvGunyah *vm, uint64_t gpa, uint64_t size) {
    (void)vm;
    if (!lent || gpa != RUN_BASE + DEFAULT_DTB_OFFSET || size != DTB_RESERVED) abort();
    return 0;
}
int mock_vcpu(HvGunyah *vm, uint32_t id, size_t *index) {
    (void)vm; if (id) abort(); *index = 0; return 0;
}
int mock_start(HvGunyah *vm) { vm->started = 1; return 0; }
int mock_run(HvGunyah *vm, size_t index, const HvGunyahMmio *mmio, HvGunyahStatus *status) {
    static int calls;
    if (!vm->started || index) abort();
    if (getenv("MOCK_BLOCK")) for (;;) pause();
    if (calls++) { status->status = GH_VM_STATUS_EXITED; return HV_GUNYAH_VM_STATUS; }
    if (getenv("MOCK_READ")) { if (mmio->read) abort(); errno = ENOSYS; return -1; }
    uint8_t data[8] = {0x41, 0x42};
    uint64_t addr = getenv("MOCK_OTHER_MMIO") ? 0x10000001 : 0x10000000;
    uint32_t len = getenv("MOCK_WIDTH") ? (uint32_t)atoi(getenv("MOCK_WIDTH")) : 2;
    if (mmio->write(mmio->opaque, addr, data, len)) return -1;
    return HV_GUNYAH_MMIO_HANDLED;
}
void mock_destroy(HvGunyah *vm) { (void)vm; }
int main(int argc, char **argv) { return runner_main(argc, argv); }
'''


@unittest.skipUnless(os.name == "posix" and shutil.which("cc"), "requires local Linux C compiler")
class RunnerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="gunyah-runner-tests-")
        cls.directory = Path(cls.temporary.name)
        cls.binary = cls.directory / "runner"
        cls.mock = cls.directory / "mock-runner"
        flags = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread", "-I", str(ROOT / "host")]
        subprocess.run(flags + [str(ROOT / "android/native/gunyah_runner.c"),
                               str(ROOT / "host/gunyah.c"), str(ROOT / "host/gunyah_memory.c"),
                               "-o", str(cls.binary)], check=True)
        harness = cls.directory / "harness.c"
        harness.write_text(HARNESS.replace("RUNNER_SOURCE", json.dumps(str(ROOT / "android/native/gunyah_runner.c"))))
        subprocess.run(flags + [str(harness), "-o", str(cls.mock)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def setUp(self):
        self.image = self.directory / "payload.bin"
        self.image.write_bytes(b"AAAA")
        self.dtb = self.directory / "guest.dtb"
        # Minimal bounded FDT container; not a bootable RM/proxy configuration.
        self.good_dtb = struct.pack(">10I", 0xD00DFEED, 72, 56, 72, 40, 17, 16, 0, 0, 16)
        self.good_dtb += bytes(16) + struct.pack(">4I", 1, 0, 2, 9)
        self.dtb.write_bytes(self.good_dtb)
        self.args = ["--image", str(self.image), "--dtb", str(self.dtb), "--memory-mib", "64"]

    def invoke(self, args=None, **environment):
        env = {k: v for k, v in os.environ.items() if not k.startswith("MOCK_")}
        env.update(environment)
        p = subprocess.Popen([str(self.mock)] + (self.args if args is None else args),
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        # Keep the write end open while the runner lives; communicate(input=...)
        # would immediately close it and intentionally revoke this protocol.
        p.stdin.write(b"G")
        p.stdin.flush()
        try:
            p.wait(timeout=5)
        except BaseException:
            p.kill()
            p.wait()
            raise
        finally:
            p.stdin.close()
        out, err = p.stdout.read().decode(), p.stderr.read().decode()
        p.stdout.close()
        p.stderr.close()
        return p.returncode, out, err

    def assert_rejected_before_device(self, args=None, **environment):
        rc, out, err = self.invoke(args, **environment)
        self.assertEqual(rc, 1, (out, err))
        self.assertNotIn("MOCK_DEVICE_OPEN", err)
        return out

    def test_argument_bounds_and_alignment(self):
        for extra in (["--memory-mib", "4097"], ["--base", "0x90000000"],
                      ["--dtb-offset", "1"], ["--dtb-offset", "67108864"],
                      ["--memory-mib", "-64"], ["--unknown", "1"]):
            with self.subTest(extra=extra):
                self.assert_rejected_before_device(self.args + extra)
        for size in ("0", "63", "4097", "18446744073709551616"):
            self.assert_rejected_before_device(self.args[:-1] + [size])

    def test_corrupt_fdt_and_truncation(self):
        cases = [b"bad", bytes(72), self.good_dtb[:50]]
        for offset, value in ((0, 0), (4, 80), (8, 57), (16, 64), (36, 200)):
            data = bytearray(self.good_dtb)
            struct.pack_into(">I", data, offset, value)
            cases.append(bytes(data))
        for data in cases:
            with self.subTest(data=data.hex()[:30]):
                self.dtb.write_bytes(data)
                self.assertIn("stage=dtb", self.assert_rejected_before_device())

    def test_dtb_overlay_padding_and_overlap(self):
        self.dtb.write_bytes(self.good_dtb + bytes((2 << 20) - len(self.good_dtb)))
        self.assert_rejected_before_device()
        self.dtb.write_bytes(self.good_dtb)
        with self.image.open("wb") as f:
            f.truncate((16 << 20) + 1)
        self.assertIn("stage=image", self.assert_rejected_before_device())

    def test_regular_files_and_symlinks(self):
        link = self.directory / "payload-link"
        link.symlink_to(self.image)
        try:
            args = self.args.copy()
            args[1] = str(link)
            self.assert_rejected_before_device(args)
        finally:
            link.unlink()
        args[1] = str(self.directory)
        self.assert_rejected_before_device(args)

    def test_nonroot_and_kernel_gates(self):
        self.assertIn("stage=root", self.assert_rejected_before_device(MOCK_NONROOT="1"))
        for kernel in ("6.6.1", "6.12.0", "6.10.1", "5.15.0"):
            self.assertIn("stage=kernel", self.assert_rejected_before_device(MOCK_KERNEL=kernel))

    def test_mock_flow_and_no_post_lend_access(self):
        rc, out, err = self.invoke(MOCK_DEVICE="1")
        self.assertEqual(rc, 0, (out, err))
        stages = [line.split("stage=")[1].split()[0] for line in out.splitlines()]
        self.assertEqual(stages, ["begin", "abi-profile-android14-6.1", "loaded", "create",
                                  "lend", "set-dtb", "vcpu0", "start", "run",
                                  "console-write-bytes", "console-write", "run", "status", "exit"])

    def test_console_widths_and_unsupported_mmio(self):
        for width in (1, 2, 4, 8):
            rc, out, err = self.invoke(MOCK_DEVICE="1", MOCK_WIDTH=str(width))
            self.assertEqual(rc, 0, (out, err))
        for mode in ({"MOCK_READ": "1"}, {"MOCK_OTHER_MMIO": "1"}, {"MOCK_WIDTH": "3"}):
            rc, out, err = self.invoke(MOCK_DEVICE="1", **mode)
            self.assertEqual(rc, 1, (out, err))
            self.assertIn("stage=run error=38", out)  # Linux ENOSYS

    def test_lease_eof_kills_blocked_run(self):
        env = dict(os.environ, MOCK_DEVICE="1", MOCK_BLOCK="1")
        p = subprocess.Popen([str(self.mock)] + self.args, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        try:
            p.stdin.write(b"G")
            p.stdin.flush()
            while True:
                line = p.stdout.readline()
                self.assertTrue(line, "mock exited before RUN")
                if b"stage=run " in line:
                    break
            p.stdin.close()
            p.wait(timeout=3)
            self.assertEqual(p.returncode, -9)  # watchdog SIGKILL, not a device result
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
            if not p.stdin.closed:
                p.stdin.close()
            p.stdout.close()
            p.stderr.close()

    def test_late_closed_lease(self):
        p = subprocess.run([str(self.mock)] + self.args, input=b"G", capture_output=True, timeout=5)
        self.assertEqual(p.returncode, 1)
        self.assertIn(b"stage=lease", p.stdout)
        self.assertNotIn(b"MOCK_DEVICE_OPEN", p.stderr)


if __name__ == "__main__":
    unittest.main()
