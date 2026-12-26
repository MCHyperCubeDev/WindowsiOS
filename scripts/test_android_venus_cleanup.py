"""Run the real Venus device teardown on Android, without starting a VM."""

import argparse
import json
from pathlib import Path
import shlex
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--adb-port", default="5038")
    parser.add_argument("--baseline", action="store_true",
                        help="also reproduce the pre-fix destroyed-mutex abort")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    source = root / ".cache/android/downloads/utm-virglrenderer"
    build = root / ".cache/android/gpu-build/virglrenderer"
    output = root / "build/android"
    adb = root / ".cache/android/sdk/platform-tools/adb.exe"
    commands = json.loads((build / "compile_commands.json").read_text())
    entry = next(item for item in commands if
                 item["file"].replace("\\", "/").endswith("/vkr_device.c"))
    flags = [item.strip('"') for item in
             shlex.split(entry["command"], posix=False)]
    flags = flags[:flags.index("-MD")]
    flags = [item for item in flags
             if not item.startswith("-Werror") and item != "-DNDEBUG"]
    flags.extend(["-ffunction-sections", "-fdata-sections",
                  "-Wl,--gc-sections", "-O1", "-UNDEBUG",
                  "-I" + str(source / "src/venus")])
    adb_flags = [str(adb), "-P", args.adb_port, "-s", args.serial]
    sources = [("after", source / "src/venus/vkr_device.c")]
    if args.baseline:
        baseline = output / "venus-device-cleanup-before.c"
        baseline.write_bytes(subprocess.check_output(
            ["git", "-C", str(source), "show",
             "HEAD:src/venus/vkr_device.c"]))
        sources.insert(0, ("before", baseline))
    for label, device_source in sources:
        executable = output / ("venus-cleanup-" + label)
        command = flags + [str(root / "tests/test_venus_device_cleanup.c"),
                           str(device_source), str(build / "src/mesa/libmesa.a"),
                           "-llog", "-lm", "-o", str(executable)]
        compiled = subprocess.run(command, cwd=build, capture_output=True)
        (output / ("venus-cleanup-" + label + "-build.log")).write_bytes(
            compiled.stdout + compiled.stderr)
        compiled.check_returncode()
        target = "/data/local/tmp/venus-cleanup-" + label
        subprocess.run(adb_flags + ["push", str(executable), target],
                       check=True)
        subprocess.run(adb_flags + ["shell", "chmod", "755", target],
                       check=True)
        ran = subprocess.run(adb_flags + ["shell", target],
                             capture_output=True)
        text = ran.stdout + ran.stderr
        (output / ("venus-cleanup-" + label + ".log")).write_bytes(text)
        print(text.decode("utf-8", errors="replace").strip(), flush=True)
        if label == "before":
            if ran.returncode == 0 or b"destroyed mutex" not in text:
                raise RuntimeError("Baseline did not reproduce the expected abort")
        else:
            ran.check_returncode()
            if b"PASS: Venus teardown with 0..32 live objects" not in text:
                raise RuntimeError("Fixed teardown did not finish every case")


if __name__ == "__main__":
    main()
