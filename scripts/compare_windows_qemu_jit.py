"""Isolated bare-metal A64 comparison. Never attaches guest disks or existing VMs."""
import argparse
import ctypes
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import time

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "desktop/tests/qemu-tcg"
NAMES = ["long-add", "short-loop", "dead-flags", "register-mix", "branch-ring"]


def run(command, *, affinity=None, timeout=60):
    process = subprocess.Popen(
        [str(arg) for arg in command], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        creationflags=subprocess.CREATE_NO_WINDOW,
        env={**os.environ, "TEMP": str(ROOT / ".cache/desktop/tmp"),
             "TMP": str(ROOT / ".cache/desktop/tmp")})
    try:
        if affinity is not None:
            kernel = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
            if not kernel.SetProcessAffinityMask(int(process._handle), affinity):
                raise ctypes.WinError(ctypes.get_last_error())
        out, error = process.communicate(timeout=timeout)
        out, error = out.decode("utf-8", "replace"), error.decode("utf-8", "replace")
        if process.returncode:
            raise RuntimeError(f"{command[0]} exited {process.returncode}\n{out}\n{error}")
        return out
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default=r"C:\Program Files\qemu\qemu-system-aarch64.exe")
    parser.add_argument("--cpu", default="cortex-a76")
    parser.add_argument("--core", type=int, default=2)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--target-ms", type=float, default=150)
    parser.add_argument("--features-only", action="store_true")
    parser.add_argument("--output", default="build/desktop-port/qemu-direct-comparison-20261128")
    args = parser.parse_args()
    assert 0 <= args.core < 64 and 3 <= args.repeats <= 10 and 50 <= args.target_ms <= 1000
    output = (ROOT / args.output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    tools = Path("C:/mingw64/bin")
    linker = ROOT / ".cache/android/downloads/android-ndk-r30-windows/android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64/bin/ld.lld.exe"
    kernel = output / "guest.elf"
    binary = output / "workloads.bin"
    iterations = [1000000] * 5
    affinity = 1 << args.core
    metadata = {"qemu": args.qemu, "version": run([args.qemu, "--version"]).strip(),
                "sha256": hashlib.file_digest(open(args.qemu, "rb"), "sha256").hexdigest(),
                "cpu": args.cpu, "logical_core": args.core,
                "clock": "CNTVCT without icount vs host QPC, warm execution",
                "notes": ["No disks attached; existing user VM left running.",
                          "One logical core, five scalar workloads, no MMU/FP/SIMD benchmark.",
                          "Cold includes first dispatch and translation, not pure compiler time."]}

    def build(repeats):
        (output / "config.h").write_text(
            f"#define BENCH_ITERATIONS {{{','.join(str(n)+'ull' for n in iterations)}}}\n"
            f"#define BENCH_REPEATS {repeats}\n", encoding="ascii")
        run([tools / "clang.exe", "--target=aarch64-none-elf", "-march=armv8-a",
             "-mgeneral-regs-only", "-ffreestanding", "-fno-stack-protector", "-fno-builtin",
             "-O2", "-g", "-I", output, "-c", SOURCE / "guest.c", "-o", output / "guest.o"])
        for name in ["start", "workloads"]:
            run([tools / "clang.exe", "--target=aarch64-none-elf", "-march=armv8.5-a",
                 "-c", SOURCE / (name + ".S"), "-o", output / (name + ".o")])
        run([linker, "-T", SOURCE / "guest.ld", output / "start.o",
             output / "guest.o", output / "workloads.o", "-o", kernel])
        run([tools / "llvm-objcopy.exe", "--dump-section", f".bench={binary}", kernel])
        symbols = {}
        for line in run([tools / "llvm-nm.exe", "-n", kernel]).splitlines():
            items = line.split()
            if len(items) == 3:
                symbols[items[2]] = int(items[0], 16)
        base = symbols["bench0"]
        return base, [symbols[f"bench{i}"] - base for i in range(5)]

    def qemu(label, repeats):
        command = [args.qemu, "-machine", "virt,gic-version=3", "-cpu", args.cpu,
                   "-accel", "tcg,thread=multi,tb-size=1024", "-smp", "1", "-m", "128",
                   "-nodefaults", "-display", "none", "-monitor", "none",
                   "-serial", "stdio", "-kernel", kernel]
        data = run(command, affinity=affinity)
        (output / (label + "-qemu.log")).write_text(data, encoding="utf-8")
        if "DONE" not in data:
            raise RuntimeError("Guest did not finish.")
        frequency = int(next(line.split()[1] for line in data.splitlines() if line.startswith("FREQ")), 16)
        results = [[] for _ in NAMES]
        for line in data.splitlines():
            if line.startswith("WARM"):
                _, kind, rep, ticks, value = line.split()
                results[int(kind, 16)].append(
                    {"ms": int(ticks, 16) * 1000 / frequency, "value": value})
        assert all(len(row) == repeats for row in results)
        return data, results

    def direct(label, base, offsets, repeats):
        results = []
        for i, name in enumerate(NAMES):
            command = [ROOT / "build/desktop/direct-jit/windowsios_direct_bench.exe", binary,
                       hex(base), *map(str, offsets), str(iterations[i]), str(i), str(repeats)]
            data = run(command, affinity=affinity)
            (output / f"{label}-direct-{name}.log").write_text(data, encoding="utf-8")
            row = []
            for line in data.splitlines():
                if line.startswith("WARM"):
                    _, _, _, ms, value = line.split()
                    row.append({"ms": float(ms), "value": value})
            assert len(row) == repeats
            results.append(row)
        return results

    if args.features_only:
        iterations[:] = [1] * 5
        build(1)
        data, _ = qemu("features", 1)
        print(data, flush=True)
        return

    base, offsets = build(1)
    print("Calibrating QEMU and direct JIT on logical CPU", args.core, flush=True)
    _, qcal = qemu("calibration", 1)
    dcal = direct("calibration", base, offsets, 1)
    for i in range(5):
        assert qcal[i][0]["value"] == dcal[i][0]["value"], NAMES[i]
        fastest = min(qcal[i][0]["ms"], dcal[i][0]["ms"])
        iterations[i] = min(300000000, max(1000000, math.ceil(iterations[i] * args.target_ms / fastest)))
    base, offsets = build(1)
    pairs = []
    # Alternate order each pair so gradual frequency/background-load changes affect both.
    for r in range(args.repeats):
        start = time.time()
        if r % 2:
            d = direct(f"sample-{r}", base, offsets, 1)
            data, q = qemu(f"sample-{r}", 1)
        else:
            data, q = qemu(f"sample-{r}", 1)
            d = direct(f"sample-{r}", base, offsets, 1)
        for i in range(5):
            assert q[i][0]["value"] == d[i][0]["value"], (NAMES[i], q[i], d[i])
        pairs.append({"qemu": q, "direct": d, "elapsed_seconds": time.time()-start})
        print(f"Finished pair {r+1}/{args.repeats}", flush=True)
    rows = []
    for i, name in enumerate(NAMES):
        qm = [sample["qemu"][i][0]["ms"] for sample in pairs]
        dm = [sample["direct"][i][0]["ms"] for sample in pairs]
        row = {"name": name, "iterations": iterations[i], "qemu_ms": statistics.median(qm),
               "direct_ms": statistics.median(dm), "qemu_range": [min(qm), max(qm)],
               "direct_range": [min(dm), max(dm)]}
        row["direct_time_div_qemu"] = row["direct_ms"] / row["qemu_ms"]
        rows.append(row)
        print(json.dumps(row), flush=True)
    metadata.update({"rows": rows, "samples": pairs, "base": hex(base), "offsets": offsets,
                     "features": [line for line in data.splitlines() if line.startswith(("ID", "FEATURE"))]})
    (output / "results.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
