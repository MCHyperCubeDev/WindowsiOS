"""Read WindowsiOS VM diagnostics from the Android app over ADB."""

import argparse
import csv
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid
from zipfile import BadZipFile, ZipFile


ROOT = Path(__file__).resolve().parents[1]
PACKAGE = "org.windowsios.android"
PNG = b"\x89PNG\r\n\x1a\n"
OUTPUTS = {"ramfb", "virtio-scanout-0", "virtio-pending-0", "android-surface"}


def unpack_capture(path, directory):
    with ZipFile(path) as archive:
        if bad_entry := archive.testzip():
            raise ValueError(f"Bad ZIP checksum: {bad_entry}")
        metadata = ("status.txt", "duration-ms.txt", "samples.tsv", "backend-before.txt", "backend-after.txt")
        for name in metadata:
            (directory / name).write_bytes(archive.read(name))
        status = (directory / "status.txt").read_text(encoding="utf-8").strip()
        duration = int(archive.read("duration-ms.txt"))
        if not 0 <= duration <= 15_000:
            raise ValueError("Invalid capture duration")
        samples = csv.DictReader(io.StringIO(archive.read("samples.tsv").decode("utf-8")), delimiter="\t")
        if samples.fieldnames != ["elapsed_ms", "file", "pixelcopy"]:
            raise ValueError("Invalid sample index")
        frames = []
        last = -1
        for sample in samples:
            elapsed, name, result = int(sample["elapsed_ms"]), sample["file"], int(sample["pixelcopy"])
            if elapsed < 0 or elapsed < last or bool(name) != (result == 0):
                raise ValueError("Invalid sample timestamp or result")
            last = elapsed
            if not name:
                continue
            if name != f"frame-{len(frames):04d}.png":
                raise ValueError(f"Unexpected frame name: {name}")
            data = archive.read(name)
            if not data.startswith(PNG):
                raise ValueError(f"Invalid PNG: {name}")
            (directory / name).write_bytes(data)
            frames.append((elapsed, name))
        return status, duration, frames


def encode_video(ffmpeg, directory, duration, frames):
    timeline = ["ffconcat version 1.0"]
    for index, (elapsed, name) in enumerate(frames):
        next_ms = frames[index + 1][0] if index + 1 < len(frames) else duration
        timeline.extend((f"file '{name}'", f"duration {max(1, next_ms - elapsed) / 1000:.3f}"))
    timeline.append(f"file '{frames[-1][1]}'")
    (directory / "timeline.ffconcat").write_text("\n".join(timeline) + "\n", encoding="ascii")
    subprocess.run(
        [ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "concat", "-i", "timeline.ffconcat",
         "-t", f"{max(40, duration - frames[0][0]) / 1000:.3f}", "-vf",
         "fps=25,pad=ceil(iw/2)*2:ceil(ih/2)*2", "-c:v", "libx264", "-pix_fmt", "yuv420p", "display.mp4"],
        cwd=directory, check=True, timeout=60,
    )


def export_outputs(report, directory):
    text = report.read("outputs.tsv").decode("ascii")
    rows = csv.DictReader(io.StringIO(text), delimiter="\t")
    if rows.fieldnames != ["source", "elapsed_ms", "width", "height", "state", "file"]:
        raise ValueError("Invalid video output index")
    seen = set()
    for row in rows:
        source, name = row["source"], row["file"]
        width, height = int(row["width"]), int(row["height"])
        candidate = re.fullmatch(r"virtio-resource-[1-9][0-9]{0,9}", source)
        if (source not in OUTPUTS and not candidate and source != "virtio-candidates") or \
                source in seen or int(row["elapsed_ms"]) < 0:
            raise ValueError("Invalid video output source")
        seen.add(source)
        if name:
            if name != source + ".png" or not (0 < width <= 2560 and 0 < height <= 2560):
                raise ValueError("Invalid video output file or dimensions")
            image = report.read(name)
            if (not image.startswith(PNG) or len(image) < 24 or image[12:16] != b"IHDR" or
                    int.from_bytes(image[16:20], "big") != width or int.from_bytes(image[20:24], "big") != height):
                raise ValueError(f"Invalid PNG or dimensions: {name}")
            (directory / name).write_bytes(image)
        elif (width or height) and not (candidate and 0 < width <= 8192 and 0 < height <= 8192 and
                                       row["state"] in ("no_backing", "backing_unavailable")):
            raise ValueError("Missing video output file")
        print(f"  {source}: {row['state']}" + (f" {width}x{height}" if width and height else "") +
              (f" — {name}" if name else ""))
    if not OUTPUTS <= seen:
        raise ValueError("Incomplete video output index")
    (directory / "outputs.tsv").write_text(text, encoding="ascii")


def export_performance(text, directory):
    samples = [dict((key, int(value)) for key, value in
                    (field.split("=", 1) for field in line.split()))
               for line in text.splitlines() if line.strip()]
    if len(samples) < 2 or any(b["elapsed_ms"] <= a["elapsed_ms"] for a, b in zip(samples, samples[1:])):
        raise ValueError("Performance capture has no usable time window")
    if len({sample["session_ms"] for sample in samples if "session_ms" in sample}) > 1:
        raise ValueError("Performance capture spans different VM sessions")
    metrics = {
        "present_fps": ("frames", 1000),
        "skipped_per_s": ("skipped", 1000),
        "scanout_updates_per_s": ("scanout_updates", 1000),
        "process_cpu_pct": ("process_cpu_ms", 100),
        "jit_blocks_per_s": ("jit_translations", 1000),
        "jit_capacity_requests_per_s": ("jit_full_requests", 1000),
        "jit_sampled_blocks_per_s": ("jit_sampled", 1000),
        "jit_sample_repeat_compile_ms_per_s": ("jit_sample_repeat_ticks", 1 / 24),
        "tlb_refill_attempts_per_s": ("tlb_refill_attempts", 1000),
        "tlb_refill_successes_per_s": ("tlb_refill_successes", 1000),
        "tlb_cross_refill_attempts_per_s": ("tlb_cross_refill_attempts", 1000),
        "tlb_cross_refill_successes_per_s": ("tlb_cross_refill_successes", 1000),
        "tlb_cross_refill_walks_per_s": ("tlb_cross_refill_walks", 1000),
        "tlb_window_hint_hits_per_s": ("tlb_window_hint_hits", 1000),
        "tlb_window_scans_per_s": ("tlb_window_scans", 1000),
        "tlb_user_fill_compactions_per_s": ("tlb_user_fill_compactions", 1000),
        "tlb_kernel_fill_compactions_per_s": ("tlb_kernel_fill_compactions", 1000),
        "tlb_user_fill_records_removed_per_s": ("tlb_user_fill_records_removed", 1000),
        "tlb_kernel_fill_records_removed_per_s": ("tlb_kernel_fill_records_removed", 1000),
        "memory_full_helpers_per_s": ("helper_mem", 1000),
        "exception_helpers_per_s": ("helper_exception", 1000),
        "eret_helpers_per_s": ("helper_eret", 1000),
        "exception_light_resumes_per_s": ("light_resumes", 1000),
        "helper_calls_per_s": ("helper_all_calls", 1000),
        "helper_wall_ms_per_s": ("helper_all_ticks", 1 / 24),
        "jit_compiled_mapped_runs_per_s": ("jit_mapped_runs", 1000),
        "jit_compiled_mapped_insns_per_s": ("jit_mapped_insns", 1000),
        "jit_compiled_mapped_memory_insns_per_s": ("jit_mapped_memory_insns", 1000),
        "jit_ms_per_s": ("jit_ticks", 1 / 24),
        "jit_claim_waits_per_s": ("jit_claim_waits", 1000),
        "jit_claim_wait_ms_per_s": ("jit_claim_wait_ticks", 1 / 24),
        "jit_publish_waits_per_s": ("jit_publish_waits", 1000),
        "jit_publish_wait_ms_per_s": ("jit_publish_wait_ticks", 1 / 24),
        "tlbi_waits_per_s": ("tlbi_waits", 1000),
        "tlbi_wait_ms_per_s": ("tlbi_wait_ticks", 1 / 24),
        "tlbi_sleep_attempts_per_s": ("tlbi_sleep_attempts", 1000),
        "tlb_user_switches_per_s": ("tlb_user_switches", 1000),
        "tlb_user_switch_ms_per_s": ("tlb_user_switch_ticks", 1 / 24),
        "tlb_stash_hits_per_s": ("tlb_stash_hits", 1000),
        "tlb_stash_entries_per_s": ("tlb_stash_entries", 1000),
        "disk_read_mib_s": ("disk_read_bytes", 1000 / 1048576),
        "disk_write_mib_s": ("disk_write_bytes", 1000 / 1048576),
        "disk_flushes_per_s": ("disk_flush_ops", 1000),
        "net_rx_kib_s": ("net_rx_bytes", 1000 / 1024),
        "net_tx_kib_s": ("net_tx_bytes", 1000 / 1024),
        "gpu_fences_per_s": ("gpu_fences", 1000),
        "submit_failures_per_s": ("submit_failures", 1000),
    }
    for reason in ("cross", "align", "tail", "retry", "fault", "tag"):
        metrics[f"refill_failed_{reason}_per_s"] = (f"refill_failed_{reason}", 1000)

    resets, previous = {}, {}
    for sample in samples:
        for key, value in sample.items():
            if key in previous and value < previous[key]:
                resets.setdefault(key, []).append(sample["elapsed_ms"])
            previous[key] = value

    def difference(first, last, name):
        if name in first and name in last and last[name] >= first[name] and not any(
                first["elapsed_ms"] < reset <= last["elapsed_ms"] for reset in resets.get(name, ())):
            return last[name] - first[name]

    def rates(first, last):
        elapsed = last["elapsed_ms"] - first["elapsed_ms"]
        result = {}
        for name, (counter, scale) in metrics.items():
            delta = difference(first, last, counter)
            if delta is not None:
                result[name] = round(delta * scale / elapsed, 3)
        for name, (ticks, count) in {
            "mean_draw_ms": ("draw_ticks", "draw_attempts"),
            "mean_submit_ms": ("swap_ticks", "draw_attempts"),
            "mean_disk_io_ms": ("disk_ticks", "disk_ops"),
            "mean_disk_queue_ms": ("disk_queue_ticks", "disk_ops"),
            "mean_disk_completion_ms": ("disk_completion_ticks", "disk_ops"),
        }.items():
            total, ops = difference(first, last, ticks), difference(first, last, count)
            if total is not None and ops:
                result[name] = round(total / (24000 * ops), 3)
        # These are intervals of host wall-counter ticks, including waits.
        for name, ticks, count in (
            ("mean_tlbi_wait_us", "tlbi_wait_ticks", "tlbi_waits"),
            ("mean_tlb_user_switch_us", "tlb_user_switch_ticks", "tlb_user_switches"),
            ("mean_helper_wall_us", "helper_all_ticks", "helper_all_calls"),
        ):
            total, ops = difference(first, last, ticks), difference(first, last, count)
            if total is not None and ops:
                result[name] = round(total / (24 * ops), 3)
        for name, successes, attempts in (
            ("tlb_refill_success_pct", "tlb_refill_successes", "tlb_refill_attempts"),
            ("tlb_cross_refill_success_pct", "tlb_cross_refill_successes", "tlb_cross_refill_attempts"),
        ):
            hits, calls = difference(first, last, successes), difference(first, last, attempts)
            # Concurrent telemetry is not a single atomic snapshot. Do not
            # manufacture a percentage from an inconsistent or reset interval.
            if hits is not None and calls and hits <= calls:
                result[name] = round(100 * hits / calls, 3)
        cross_walks = difference(first, last, "tlb_cross_refill_walks")
        cross_attempts = difference(first, last, "tlb_cross_refill_attempts")
        if cross_walks is not None and cross_attempts and cross_walks <= 2 * cross_attempts:
            result["tlb_cross_walks_per_attempt"] = round(cross_walks / cross_attempts, 3)
        window_hits = difference(first, last, "tlb_window_hint_hits")
        window_scans = difference(first, last, "tlb_window_scans")
        if window_hits is not None and window_scans is not None and window_hits + window_scans:
            result["tlb_window_hint_hit_pct"] = round(100 * window_hits / (window_hits + window_scans), 3)
        exceptions = difference(first, last, "helper_exception")
        erets = difference(first, last, "helper_eret")
        light = difference(first, last, "light_resumes")
        if exceptions is not None and erets is not None and light is not None and light <= exceptions + erets:
            result["exception_eret_full_helpers_per_s"] = round((exceptions + erets - light) * 1000 / elapsed, 3)
            if exceptions + erets:
                result["exception_eret_light_pct"] = round(100 * light / (exceptions + erets), 3)
        for index in range(8):
            clock, counter = f"vcpu{index}_clock", f"vcpu{index}_cpu_us"
            delta = difference(first, last, counter)
            if delta is not None and first.get(clock) == last.get(clock):
                result[f"vcpu{index}_cpu_pct"] = round(delta / (10 * elapsed), 3)
        if (flushes := difference(first, last, "jit_flushes")) is not None:
            result["jit_flushes_delta"] = flushes
        for name, counter in {
            "disk_lifetime_max_ms": "disk_max_ticks", "disk_active_ms": "disk_active_ticks",
            "disk_completion_lifetime_max_ms": "disk_completion_max_ticks",
        }.items():
            if counter in last:
                result[name] = round(last[counter] / 24000, 3)
        return result

    rows = [samples[0]] + [{**last, **rates(first, last)} for first, last in zip(samples, samples[1:])]
    with (directory / "performance.csv").open("w", encoding="utf-8", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(dict.fromkeys(key for row in rows for key in row)))
        writer.writeheader()
        writer.writerows(rows)
    summary = rates(samples[0], samples[-1])
    (directory / "performance-summary.json").write_text(
        json.dumps({
            "duration_ms": samples[-1]["elapsed_ms"] - samples[0]["elapsed_ms"],
            "sample_count": len(samples), "metrics": summary,
            "limitations": [
                "Tick-derived durations are host wall time, not thread CPU time.",
                "Refill and exception ratios describe their counters, not all native guest accesses.",
                "Missing, reset or inconsistent counters omit the affected derived metric.",
            ],
        }, indent=2) + "\n", encoding="utf-8")
    return summary


def capture(args):
    bundled_adb = ROOT / ".cache/android/sdk/platform-tools/adb.exe"
    adb = args.adb or (str(bundled_adb) if bundled_adb.is_file() else shutil.which("adb"))
    if not adb:
        raise ValueError("ADB not found; supply --adb")
    command = [adb, "-P", str(args.port)]
    if args.serial:
        command += ["-s", args.serial]
    package = args.package

    def run(*options, timeout=10):
        return subprocess.run(command + list(options), capture_output=True, timeout=timeout)

    def diagnostic(result):
        return (result.stderr + result.stdout).decode("utf-8", errors="replace").strip()

    token = uuid.uuid4().hex
    remote = f"cache/vm-display-{token}.zip"
    live_file = f"cache/vm-display-{token}.tsv"
    live_offset = 0

    def show_live(data):
        nonlocal live_offset
        if data:
            sys.stdout.write(data.decode("ascii"))
            sys.stdout.flush()
            live_offset += len(data)

    check = run("shell", "run-as", package, "id")
    if check.returncode:
        raise RuntimeError(f"ADB or APK not ready: {diagnostic(check)}")
    result = run("shell", "am", "broadcast", "--receiver-foreground", "-a",
                 PACKAGE + ".CAPTURE_VM_DISPLAY", "-p", package,
                 "--es", "token", token, "--ei", "seconds", str(-1 if args.perf else args.seconds),
                 "--ei", "perf", str(args.perf or 0), "--ez", "gpu_trace", str(args.gpu_trace).lower(),
                 "--ez", "outputs", str(args.outputs).lower(), timeout=20)
    expected = "started gpu trace" if args.gpu_trace else "started outputs" if args.outputs else "started"
    if result.returncode or not re.search(rf'\bdata="{expected}"', diagnostic(result)):
        raise RuntimeError(f"No matching capture started. Open the VM using the updated debug APK. ADB: {diagnostic(result)}")

    deadline = time.monotonic() + (args.perf or max(0, args.seconds)) + 12
    while run("shell", "run-as", package, "test", "-f", remote, timeout=5).returncode:
        if time.monotonic() >= deadline:
            raise RuntimeError("No report arrived. Check ADB connectivity and logcat -s VmDisplayDebug.")
        if args.live:
            chunk = run("exec-out", "run-as", package, "tail", "-c", f"+{live_offset + 1}", live_file)
            if not chunk.returncode:
                show_live(chunk.stdout)
        time.sleep(0.4)

    directory = args.output.resolve() / f"vm-display-{token}"
    directory.mkdir(parents=True)
    archive = directory / "capture.zip"
    with archive.open("wb") as output:
        result = subprocess.run(command + ["exec-out", "run-as", package, "cat", remote],
                                stdout=output, stderr=subprocess.PIPE, timeout=60)
    if result.returncode:
        raise RuntimeError(f"ADB transfer failed: {result.stderr.decode(errors='replace')}")
    status, duration, frames = unpack_capture(archive, directory)
    run("shell", "run-as", package, "rm", "-f", remote)
    (directory / "capture-target.json").write_text(
        json.dumps({"package": package, "adb_port": args.port, "serial": args.serial}, indent=2) + "\n",
        encoding="utf-8")
    if args.live:
        with ZipFile(archive) as report:
            show_live(report.read("gpu-events.tsv")[live_offset:])
    print(f"{status}\nReport: {archive}", flush=True)
    if args.outputs:
        with ZipFile(archive) as report:
            export_outputs(report, directory)
            return int(not any(directory.glob("*.png")))
    if args.perf:
        with ZipFile(archive) as report:
            text = report.read("performance.txt").decode("ascii")
            if args.gpu_trace:
                for name in ("gpu-events.tsv", "gpu-trace-start-ms.txt"):
                    (directory / name).write_bytes(report.read(name))
                print(f"GPU trace: {directory / 'gpu-events.tsv'}")
        summary = export_performance(text, directory)
        print(f"Performance: {directory / 'performance.csv'}")
        print(f"Summary: {directory / 'performance-summary.json'}")
        for name, value in summary.items():
            print(f"  {name}: {value:g}")
        return 0
    print(f"Surface frames: {len(frames)}")
    if args.seconds > 0 and frames:
        ffmpeg = shutil.which("ffmpeg")
        if not ffmpeg:
            print("ffmpeg not found; PNG frames and sample timestamps are saved in the report.", file=sys.stderr)
        else:
            encode_video(ffmpeg, directory, duration, frames)
            print(f"Video: {directory / 'display.mp4'}")
    return int(args.seconds >= 0 and not frames)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--seconds", type=int, choices=range(-1, 16), default=0, metavar="-1..15",
                        help="-1 = backend only, 0 = screenshot (default), 1..15 = short recording")
    mode.add_argument("--perf", type=int, choices=range(1, 61), metavar="1..60",
                      help="seconds of performance sampling (no screen capture)")
    mode.add_argument("--outputs", action="store_true", help="capture every available internal display output")
    parser.add_argument("--gpu-trace", action="store_true", help="include GPU drawing events in --perf")
    parser.add_argument("--live", action="store_true", help="print --gpu-trace events during capture")
    parser.add_argument("--adb", help="path to adb")
    parser.add_argument("--port", type=int, default=5038, help="ADB server port (default: 5038)")
    parser.add_argument("--serial", help="ADB device serial when more than one device is connected")
    parser.add_argument("--package", choices=(PACKAGE, "com.antutu.ABenchMark"), default=PACKAGE,
                        help="installed VM application ID (default: %(default)s)")
    parser.add_argument("--output", type=Path, default=ROOT / "build/android/display-debug")
    args = parser.parse_args()
    if (args.gpu_trace and not args.perf) or (args.live and not args.gpu_trace):
        parser.error("--gpu-trace requires --perf; --live requires --gpu-trace")
    try:
        return capture(args)
    except (BadZipFile, KeyError, ValueError, RuntimeError, OSError, subprocess.SubprocessError) as error:
        print(f"VM display debug: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
