import json
import io
from contextlib import redirect_stdout
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace
from zipfile import ZipFile
import zlib

from scripts.vm_display_debug import PACKAGE, PNG, capture, encode_video, export_outputs, export_performance, main, unpack_capture


def png(red):
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    return (PNG + chunk(b"IHDR", struct.pack(">IIBBBBB", 3, 3, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress((b"\0" + bytes([red, 0, 0]) * 3) * 3))
            + chunk(b"IEND", b""))


class DisplayDebugTest(unittest.TestCase):
    def test_package_cli_default_and_antutu_variant(self):
        for options, expected in (([], PACKAGE), (["--package", "com.antutu.ABenchMark"], "com.antutu.ABenchMark")):
            with patch("sys.argv", ["vm_display_debug.py", "--perf", "30", *options]), \
                    patch("scripts.vm_display_debug.capture", return_value=0) as run:
                self.assertEqual(main(), 0)
                self.assertEqual(run.call_args.args[0].package, expected)

    def test_capture_routes_every_adb_step_to_selected_package_but_keeps_action(self):
        for package in (PACKAGE, "com.antutu.ABenchMark"):
            with self.subTest(package=package), tempfile.TemporaryDirectory() as temporary, \
                    redirect_stdout(io.StringIO()):
                payload = io.BytesIO()
                with ZipFile(payload, "w") as archive:
                    for name, text in (
                        ("status.txt", "finished"), ("duration-ms.txt", "1000"),
                        ("samples.tsv", "elapsed_ms\tfile\tpixelcopy\n"),
                        ("backend-before.txt", "ready"), ("backend-after.txt", "ready"),
                        ("performance.txt", "elapsed_ms=0 helper_mem=1\nelapsed_ms=1000 helper_mem=2\n"),
                        ("gpu-events.tsv", "first\nlast\n"), ("gpu-trace-start-ms.txt", "0"),
                    ):
                        archive.writestr(name, text)
                commands, polls = [], 0

                def run(command, **kwargs):
                    nonlocal polls
                    commands.append(command)
                    stdout = b""
                    result = 0
                    if "broadcast" in command:
                        stdout = b'Broadcast completed: result=0, data="started gpu trace"'
                    elif "test" in command:
                        polls += 1
                        result = int(polls == 1)
                    elif "tail" in command:
                        stdout = b"first\n"
                    elif "cat" in command:
                        kwargs["stdout"].write(payload.getvalue())
                    return SimpleNamespace(returncode=result, stdout=stdout, stderr=b"")

                args = SimpleNamespace(adb="test-adb", port=5038, serial="test-device", package=package,
                                       perf=1, seconds=0, gpu_trace=True, live=True, outputs=False,
                                       output=Path(temporary))
                with patch("scripts.vm_display_debug.subprocess.run", side_effect=run), \
                        patch("scripts.vm_display_debug.time.sleep"):
                    self.assertEqual(capture(args), 0)
                self.assertGreaterEqual(len(commands), 7)
                for command in commands:
                    self.assertEqual(command[:5], ["test-adb", "-P", "5038", "-s", "test-device"])
                    if "run-as" in command:
                        self.assertEqual(command[command.index("run-as") + 1], package)
                broadcast = next(command for command in commands if "broadcast" in command)
                self.assertEqual(broadcast[broadcast.index("-a") + 1], PACKAGE + ".CAPTURE_VM_DISPLAY")
                self.assertEqual(broadcast[broadcast.index("-p") + 1], package)
                target = json.loads(next(Path(temporary).glob("*/capture-target.json")).read_text())
                self.assertEqual(target, {"package": package, "adb_port": 5038, "serial": "test-device"})
                self.assertTrue(next(Path(temporary).glob("*/performance-summary.json")).is_file())

    def test_exports_active_and_pending_outputs_separately(self):
        with tempfile.TemporaryDirectory() as temporary, redirect_stdout(io.StringIO()):
            directory = Path(temporary)
            path = directory / "capture.zip"
            with ZipFile(path, "w") as report:
                report.writestr("outputs.tsv", "source\telapsed_ms\twidth\theight\tstate\tfile\n"
                    "ramfb\t8\t3\t3\tactive\tramfb.png\n"
                    "virtio-scanout-0\t8\t0\t0\tunavailable\t\n"
                    "virtio-pending-0\t8\t3\t3\tpending\tvirtio-pending-0.png\n"
                    "virtio-resource-3\t8\t1024\t768\tno_backing\t\n"
                    "virtio-resource-4\t8\t3\t3\tcandidate\tvirtio-resource-4.png\n"
                    "android-surface\t12\t0\t0\tpixelcopy_3\t\n")
                report.writestr("ramfb.png", png(0))
                report.writestr("virtio-pending-0.png", png(255))
                report.writestr("virtio-resource-4.png", png(255))
            with ZipFile(path) as report:
                export_outputs(report, directory)
            self.assertEqual((directory / "ramfb.png").read_bytes(), png(0))
            self.assertEqual((directory / "virtio-pending-0.png").read_bytes(), png(255))
            self.assertEqual((directory / "virtio-resource-4.png").read_bytes(), png(255))
            self.assertFalse((directory / "virtio-resource-3.png").exists())
            self.assertFalse((directory / "android-surface.png").exists())

    def test_performance_rates_skip_missing_and_restarted_counters(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            summary = export_performance(
                "elapsed_ms=0 frames=10 draw_attempts=10 draw_ticks=480000 vcpu0_clock=-6 vcpu0_cpu_us=10\n"
                "elapsed_ms=500 frames=35 draw_attempts=35 draw_ticks=1680000\n"
                "elapsed_ms=1000 frames=60 draw_attempts=60 draw_ticks=2880000 vcpu0_clock=-7 vcpu0_cpu_us=20\n",
                directory,
            )
            self.assertEqual(summary, {"present_fps": 50, "mean_draw_ms": 2})
            self.assertIn("present_fps", (directory / "performance.csv").read_text())

    def test_reports_mapping_compilation_coverage(self):
        with tempfile.TemporaryDirectory() as temporary:
            summary = export_performance(
                "elapsed_ms=0 jit_mapped_runs=2 jit_mapped_insns=20 jit_mapped_memory_insns=8\n"
                "elapsed_ms=500 jit_mapped_runs=5 jit_mapped_insns=40 jit_mapped_memory_insns=16\n",
                Path(temporary),
            )
            self.assertEqual(summary, {
                "jit_compiled_mapped_runs_per_s": 6,
                "jit_compiled_mapped_insns_per_s": 40,
                "jit_compiled_mapped_memory_insns_per_s": 16,
            })

    def test_engine_fastpath_interval_rates_and_ratio_denominators(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            first = {
                "elapsed_ms": 1000, "session_ms": 123,
                "tlb_refill_attempts": 100, "tlb_refill_successes": 80,
                "tlb_cross_refill_attempts": 20, "tlb_cross_refill_successes": 10,
                "tlb_cross_refill_walks": 30, "tlb_window_hint_hits": 40, "tlb_window_scans": 10,
                "helper_exception": 50, "helper_eret": 60, "light_resumes": 90,
                "helper_mem": 1000, "helper_all_calls": 2000, "helper_all_ticks": 240000,
                "tlbi_waits": 20, "tlbi_wait_ticks": 24000, "tlbi_sleep_attempts": 5,
                "tlb_user_switches": 10, "tlb_user_switch_ticks": 48000,
                "tlb_user_fill_compactions": 4, "tlb_user_fill_records_removed": 200,
                "refill_failed_cross": 10,
            }
            increments = {
                "elapsed_ms": 2000, "session_ms": 0,
                "tlb_refill_attempts": 400, "tlb_refill_successes": 300,
                "tlb_cross_refill_attempts": 20, "tlb_cross_refill_successes": 15,
                "tlb_cross_refill_walks": 30, "tlb_window_hint_hits": 90, "tlb_window_scans": 30,
                "helper_exception": 50, "helper_eret": 50, "light_resumes": 80,
                "helper_mem": 600, "helper_all_calls": 1000, "helper_all_ticks": 480000,
                "tlbi_waits": 8, "tlbi_wait_ticks": 96000, "tlbi_sleep_attempts": 12,
                "tlb_user_switches": 4, "tlb_user_switch_ticks": 192000,
                "tlb_user_fill_compactions": 2, "tlb_user_fill_records_removed": 600,
                "refill_failed_cross": 6,
            }
            second = {key: value + increments[key] for key, value in first.items()}
            text = "\n".join(" ".join(f"{key}={value}" for key, value in sample.items())
                             for sample in (first, second))
            summary = export_performance(text, directory)
            expected = {
                "tlb_refill_success_pct": 75, "tlb_cross_refill_success_pct": 75,
                "tlb_cross_walks_per_attempt": 1.5, "tlb_window_hint_hit_pct": 75,
                "exception_eret_light_pct": 80, "exception_eret_full_helpers_per_s": 10,
                "exception_light_resumes_per_s": 40, "memory_full_helpers_per_s": 300,
                "helper_wall_ms_per_s": 10, "mean_helper_wall_us": 20,
                "mean_tlbi_wait_us": 500, "mean_tlb_user_switch_us": 2000,
                "tlbi_sleep_attempts_per_s": 6, "tlb_user_fill_compactions_per_s": 1,
                "tlb_user_fill_records_removed_per_s": 300, "refill_failed_cross_per_s": 3,
            }
            for key, value in expected.items():
                self.assertEqual(summary[key], value, key)
            report = json.loads((directory / "performance-summary.json").read_text())
            self.assertEqual(report["duration_ms"], 2000)
            self.assertEqual(report["sample_count"], 2)
            self.assertEqual(report["metrics"], summary)
            self.assertIn("not thread CPU time", report["limitations"][0])

    def test_engine_ratios_omit_missing_reset_zero_and_inconsistent_endpoints(self):
        cases = (
            # No calls in the interval: no artificial 100% success.
            ("tlb_refill_attempts=10 tlb_refill_successes=10", "tlb_refill_attempts=10 tlb_refill_successes=10"),
            # Counter reset and partial telemetry.
            ("tlb_refill_attempts=100 tlb_refill_successes=90", "tlb_refill_attempts=20 tlb_refill_successes=10"),
            ("tlb_refill_attempts=10", "tlb_refill_attempts=20"),
            # Non-atomic snapshots must not produce success percentages above 100.
            ("tlb_refill_attempts=10 tlb_refill_successes=10", "tlb_refill_attempts=11 tlb_refill_successes=12"),
        )
        with tempfile.TemporaryDirectory() as temporary:
            for first, last in cases:
                summary = export_performance(f"elapsed_ms=0 {first}\nelapsed_ms=1000 {last}", Path(temporary))
                self.assertNotIn("tlb_refill_success_pct", summary)
            summary = export_performance(
                "elapsed_ms=0 helper_exception=0 helper_eret=0 light_resumes=0 "
                "tlb_cross_refill_attempts=0 tlb_cross_refill_walks=0\n"
                "elapsed_ms=1000 helper_exception=1 helper_eret=1 light_resumes=3 "
                "tlb_cross_refill_attempts=1 tlb_cross_refill_walks=3", Path(temporary))
            self.assertNotIn("exception_eret_light_pct", summary)
            self.assertNotIn("exception_eret_full_helpers_per_s", summary)
            self.assertNotIn("tlb_cross_walks_per_attempt", summary)

    def test_performance_capture_rejects_mixed_vm_sessions(self):
        with tempfile.TemporaryDirectory() as temporary:
            with self.assertRaisesRegex(ValueError, "different VM sessions"):
                export_performance("elapsed_ms=0 session_ms=1 frames=1\n"
                                   "elapsed_ms=1000 session_ms=2 frames=10", Path(temporary))

    def test_summary_does_not_hide_a_mid_capture_counter_reset(self):
        with tempfile.TemporaryDirectory() as temporary:
            summary = export_performance(
                "elapsed_ms=0 helper_mem=100 tlb_refill_attempts=100 tlb_refill_successes=80\n"
                "elapsed_ms=1000 helper_mem=0 tlb_refill_attempts=0 tlb_refill_successes=0\n"
                "elapsed_ms=2000 helper_mem=300 tlb_refill_attempts=400 tlb_refill_successes=300\n",
                Path(temporary))
            self.assertNotIn("memory_full_helpers_per_s", summary)
            self.assertNotIn("tlb_refill_success_pct", summary)

    def test_reports_active_disk_stall_without_a_completed_request(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            summary = export_performance(
                "elapsed_ms=0 disk_ops=3 disk_flush_ops=1 disk_max_ticks=48000 disk_active_ticks=0 disk_pending=0\n"
                "elapsed_ms=1000 disk_ops=3 disk_flush_ops=1 disk_max_ticks=48000 disk_active_ticks=24000000 disk_pending=4\n",
                directory,
            )
            self.assertEqual(summary["disk_active_ms"], 1000)
            self.assertEqual(summary["disk_lifetime_max_ms"], 2)
            self.assertEqual(summary["disk_flushes_per_s"], 0)
            self.assertNotIn("mean_disk_io_ms", summary)
            self.assertIn("disk_pending", (directory / "performance.csv").read_text())

    def test_reports_jit_contention_in_cpu_milliseconds(self):
        with tempfile.TemporaryDirectory() as temporary:
            summary = export_performance(
                "elapsed_ms=0 jit_claim_waits=10 jit_claim_wait_ticks=24000 "
                "jit_publish_waits=5 jit_publish_wait_ticks=48000\n"
                "elapsed_ms=2000 jit_claim_waits=14 jit_claim_wait_ticks=120000 "
                "jit_publish_waits=11 jit_publish_wait_ticks=192000\n", Path(temporary))
            self.assertEqual(summary, {
                "jit_claim_waits_per_s": 2, "jit_claim_wait_ms_per_s": 2,
                "jit_publish_waits_per_s": 3, "jit_publish_wait_ms_per_s": 3,
            })

    def test_separates_tlbi_switch_and_disk_completion_waits(self):
        with tempfile.TemporaryDirectory() as temporary:
            summary = export_performance(
                "elapsed_ms=0 tlbi_wait_ticks=0 tlb_user_switch_ticks=0 disk_ops=5 "
                "disk_queue_ticks=24000 disk_completion_ticks=48000\n"
                "elapsed_ms=1000 tlbi_wait_ticks=48000 tlb_user_switch_ticks=72000 disk_ops=7 "
                "disk_queue_ticks=120000 disk_completion_ticks=288000 disk_completion_max_ticks=168000\n",
                Path(temporary))
            self.assertEqual(summary["tlbi_wait_ms_per_s"], 2)
            self.assertEqual(summary["tlb_user_switch_ms_per_s"], 3)
            self.assertEqual(summary["mean_disk_queue_ms"], 2)
            self.assertEqual(summary["mean_disk_completion_ms"], 5)
            self.assertEqual(summary["disk_completion_lifetime_max_ms"], 7)

    def fixture(self, directory, samples, duration, status="finished"):
        archive = directory / "capture.zip"
        with ZipFile(archive, "w") as report:
            report.writestr("samples.tsv", "elapsed_ms\tfile\tpixelcopy\n" + samples)
            report.writestr("duration-ms.txt", str(duration))
            report.writestr("status.txt", status)
            for name in ("backend-before.txt", "backend-after.txt"):
                report.writestr(name, "machine=ready")
            report.writestr("frame-0000.png", png(0))
            report.writestr("frame-0001.png", png(255))
        return unpack_capture(archive, directory)

    def test_distinguishes_black_frame_from_no_buffer(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            self.assertEqual(self.fixture(directory, "10\t\t3\n", 0)[2], [])
            frames = self.fixture(directory, "10\tframe-0000.png\t0\n", 0)[2]
            self.assertEqual(frames, [(10, "frame-0000.png")])
            self.assertEqual((directory / frames[0][1]).read_bytes(), png(0))

    def test_rejects_output_path_from_report(self):
        with tempfile.TemporaryDirectory() as temporary:
            with self.assertRaisesRegex(ValueError, "Unexpected frame name"):
                self.fixture(Path(temporary), "10\t../bad.png\t0\n", 0)

    @unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"), "needs ffmpeg and ffprobe")
    def test_video_uses_sample_times_and_preserves_a_gap(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            _, duration, frames = self.fixture(directory,
                "60\tframe-0000.png\t0\n260\t\t3\n680\tframe-0001.png\t0\n", 1000)
            encode_video(shutil.which("ffmpeg"), directory, duration, frames)
            video = directory / "display.mp4"
            stream = json.loads(subprocess.check_output(
                ["ffprobe", "-v", "error", "-show_streams", "-of", "json", str(video)]
            ))["streams"][0]
            self.assertEqual((stream["width"], stream["height"]), (4, 4))
            self.assertAlmostEqual(float(stream["duration"]), 0.94, delta=0.04)
            for timestamp, bright in (("0.5", False), ("0.8", True)):
                pixels = subprocess.check_output(["ffmpeg", "-v", "error", "-ss", timestamp, "-i", str(video),
                    "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", "-threads", "1", "-"])
                self.assertEqual(len(pixels), 48)
                self.assertEqual(pixels[0] > 120, bright)


if __name__ == "__main__":
    unittest.main()
