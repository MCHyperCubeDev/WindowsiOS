"""Compare fixed scalar work split over 4/8/18 QEMU TCG vCPUs; no guest disks."""
import json
from pathlib import Path
import statistics
from compare_windows_qemu_jit import ROOT, SOURCE, NAMES, run

OUT = ROOT / "build/desktop-port/qemu-smp-comparison-20261128"
TOOLS = Path("C:/mingw64/bin")
LINKER = ROOT / ".cache/android/downloads/android-ndk-r30-windows/android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64/bin/ld.lld.exe"
QEMU = Path("C:/Program Files/qemu/qemu-system-aarch64.exe")


def main():
    OUT.mkdir(exist_ok=True, parents=True)
    results = []
    for cpus in [4, 8, 18]:
        (OUT / "config.h").write_text(f"#define SMP_CPUS {cpus}\n", encoding="ascii")
        run([TOOLS / "clang.exe", "--target=aarch64-none-elf", "-march=armv8-a",
             "-mgeneral-regs-only", "-ffreestanding", "-fno-stack-protector", "-fno-builtin",
             "-O2", "-I", OUT, "-c", SOURCE / "smp_guest.c", "-o", OUT / "guest.o"])
        for name in ["start", "workloads"]:
            run([TOOLS / "clang.exe", "--target=aarch64-none-elf", "-march=armv8.5-a",
                 "-c", SOURCE / (name + ".S"), "-o", OUT / (name + ".o")])
        kernel = OUT / f"smp-{cpus}.elf"
        run([LINKER, "-T", SOURCE / "guest.ld", OUT / "start.o", OUT / "guest.o",
             OUT / "workloads.o", "-o", kernel])
        data = run([QEMU, "-machine", "virt,gic-version=3", "-cpu", "cortex-a76",
                    "-accel", "tcg,thread=multi,tb-size=1024", "-smp", str(cpus), "-m", "128",
                    "-nodefaults", "-display", "none", "-monitor", "none",
                    "-serial", "stdio", "-kernel", kernel], timeout=45)
        (OUT / f"smp-{cpus}.log").write_text(data, encoding="utf8")
        assert "DONE" in data and "FAIL" not in data, data
        freq = int(data.splitlines()[0].split()[1], 16)
        rows = [[] for _ in NAMES]
        for line in data.splitlines():
            if line.startswith("SMP"):
                _, cores, kind, rep, elapsed, value = line.split()
                assert int(cores, 16) == cpus
                rows[int(kind, 16)].append(int(elapsed, 16)*1000/freq)
        assert all(len(row) == 3 for row in rows)
        result = {"vcpus": cpus, "rows": [
            {"name": name, "median_ms": statistics.median(row), "samples_ms": row}
            for name, row in zip(NAMES, rows)]}
        results.append(result)
        print(json.dumps(result), flush=True)
    (OUT / "results.json").write_text(json.dumps({
        "cpu": "Cortex-A76", "host": "Core Ultra 5 125H / 14 cores / 18 logical processors",
        "notes": ["Background VM state was not held constant; user may stop their separate VM.",
                  "Synthetic independent scalar work, no MMU, OS, devices, locks or inter-core workload communication.",
                  "Fixed total work per case, 3 repeats; per-thread result equality checked.",
                  "Busy-wait start/end barriers are included; not a Windows benchmark."],
        "results": results}, indent=2), encoding="utf8")


if __name__ == "__main__":
    main()
