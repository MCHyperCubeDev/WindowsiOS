import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import os

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("guest_benchmarks", ROOT / "scripts/run_guest_benchmarks.py")
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)


def sample(case="integer_dependency", value=10, seconds=0.1, round_number=1):
    return {"type": "sample", "case": case, "round": round_number, "iterations": 100,
            "work_units": 100, "seconds": seconds, "value": value,
            "unit": "Miter/s", "higher_is_better": True, "valid": True}


class GuestBenchmarksTest(unittest.TestCase):
    def test_samples_reject_bad_timing_checksum_and_wrong_case(self):
        for change in ({"seconds": 0}, {"value": float("nan")}, {"valid": False},
                       {"case": "float64"}, {"iterations": True}):
            with self.subTest(change=change):
                row = sample()
                row.update(change)
                with self.assertRaises(ValueError):
                    bench.parse_samples(json.dumps(row), "integer_dependency")
        with self.assertRaises(ValueError):
            bench.parse_samples(json.dumps(sample()) + "\n" + json.dumps(sample()), "integer_dependency")

    def test_cmd_prelude_and_multiround_median(self):
        samples = [sample(value=value, round_number=index + 1) for index, value in enumerate((9, 100, 10))]
        stdout = 'C:\\Work>"benchmark.exe"\r\n' + "\n".join(json.dumps(row) for row in samples)
        _, parsed = bench.parse_samples(stdout, "integer_dependency")
        result = bench.summarize("integer_dependency", parsed, 8)
        self.assertEqual(result["median"], 10)
        self.assertAlmostEqual(result["guest_seconds"], 0.3)
        self.assertEqual(result["host_task_roundtrip_seconds"], 8)

    def test_deployment_refuses_x64_before_upload(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "test.exe"
            data = bytearray(128)
            data[:2] = b"MZ"
            data[0x3c:0x40] = (64).to_bytes(4, "little")
            data[64:68] = b"PE\0\0"
            data[68:70] = (0x8664).to_bytes(2, "little")
            binary.write_bytes(data)
            with self.assertRaises(ValueError):
                bench.deployment_command(binary, r"C:\ProgramData\WinanVMBench\test")
            data[68:70] = (0xaa64).to_bytes(2, "little")
            binary.write_bytes(data)
            command, digest = bench.deployment_command(binary, r"C:\ProgramData\WinanVMBench\test")
            self.assertIn(digest, command)
            self.assertIn("--self-test", command)

    def test_lost_submission_ack_never_requeues(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            state = {}
            bridge = bench.Bridge("http://127.0.0.1:8769", "test")
            with patch.object(bridge, "request", side_effect=TimeoutError("ack lost")) as request:
                with self.assertRaises(TimeoutError):
                    bridge.task(state, "integer_dependency", "cmd", "test", 10, directory)
                self.assertEqual(request.call_count, 1)
            saved = json.loads((directory / "run.json").read_text())
            with patch.object(bridge, "request") as request:
                with self.assertRaisesRegex(RuntimeError, "acknowledgement was lost"):
                    bridge.task(saved, "integer_dependency", "cmd", "test", 10, directory)
                request.assert_not_called()

    def test_resume_uses_existing_id_and_completed_result(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            state = {"tasks": {"integer_dependency": {"id": "a" * 32, "polled_before": True}}}
            result = {"exit_code": 0, "stdout": json.dumps(sample()), "timed_out": False}
            bridge = bench.Bridge("http://127.0.0.1:8769", "test")
            with patch.object(bridge, "request", return_value=result) as request:
                value, _ = bridge.task(state, "integer_dependency", "cmd", "test", 10, directory)
                self.assertEqual(value, result)
                request.assert_called_once_with("/result/" + "a" * 32)
            with patch.object(bridge, "request") as request:
                value, _ = bridge.task(state, "integer_dependency", "cmd", "test", 10, directory)
                self.assertEqual(value, result)
                request.assert_not_called()

    def test_native_case_names_and_smoke_results(self):
        import subprocess
        binary = ROOT / "build/android/guest-bench/winanvm-bench-x64.exe"
        if not binary.exists():
            self.skipTest("Build the x64 validation binary first")
        listed = subprocess.run([binary, "--list"], capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(listed, list(bench.CASES) + ["settings_launch"])
        with tempfile.TemporaryDirectory() as scratch:
            result = subprocess.run([binary, "--case", "all", "--rounds", "1", "--target-ms", "5",
                                     "--work-dir", scratch], capture_output=True, text=True, check=True, timeout=45)
            rows = [json.loads(line) for line in result.stdout.splitlines()]
            samples = [row for row in rows if row["type"] == "sample"]
            self.assertEqual([row["case"] for row in samples], list(bench.CASES))
            self.assertTrue(all(row["valid"] for row in samples))
            self.assertFalse(list(Path(scratch).glob("WVB*")), "Scratch files were not removed")
        invalid = subprocess.run([binary, "--case", "integer_dependency", "--rounds", "-1"],
                                 capture_output=True, text=True)
        self.assertNotEqual(invalid.returncode, 0)

    def test_agent_workflow_writes_reports_and_scaling(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            binary = root / "bench.exe"
            data = bytearray(128)
            data[:2] = b"MZ"
            data[0x3c:0x40] = (64).to_bytes(4, "little")
            data[64:68] = b"PE\0\0"
            data[68:70] = (0xaa64).to_bytes(2, "little")
            binary.write_bytes(data)

            def task(state, stage, shell, command, timeout, directory):
                if stage == "deploy":
                    return {"exit_code": 0, "stdout": '{"type":"self_test","valid":true}', "timed_out": False}, 1
                value = 20 if stage == "cpu_threads_2" else 10
                return {"exit_code": 0, "stdout": json.dumps(sample(stage, value)), "timed_out": False}, 3

            output = root / "results"
            argv = ["run_guest_benchmarks.py", "--url", "http://127.0.0.1:8769",
                    "--binary", str(binary), "--output", str(output), "--quick",
                    "--cases", "cpu_threads_1", "cpu_threads_2"]
            with patch("sys.argv", argv), patch.dict(os.environ, {"WINANVM_DEBUG_TOKEN": "test"}), \
                    patch.object(bench, "Bridge") as bridge:
                bridge.return_value.request.return_value = {"online": True}
                bridge.return_value.task.side_effect = task
                self.assertEqual(bench.main(), 0)
            state = json.loads((output / "run.json").read_text(encoding="utf-8"))
            self.assertEqual(len(state["summary"]), 2)
            self.assertIn("2.000", (output / "report.md").read_text(encoding="utf-8"))
            self.assertTrue((output / "summary.csv").is_file())


if __name__ == "__main__":
    unittest.main()
