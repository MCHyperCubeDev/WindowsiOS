import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import unittest
from unittest import mock

spec = importlib.util.spec_from_file_location("vm_cli", Path(__file__).resolve().parents[1] / "scripts/vm_cli.py")
cli = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cli)


class VmCliTest(unittest.TestCase):
    def test_overlay_requires_live_vm_and_permission_before_launch(self):
        for status in ({"running": False}, {"running": True}):
            responses = [status, {"overlayGranted": False}]
            with mock.patch.object(cli.VmCli, "control", side_effect=responses), \
                 mock.patch.object(cli.VmCli, "shell") as shell:
                with self.assertRaises(RuntimeError):
                    cli.main(["--adb", "adb", "fusion", "overlay"])
                shell.assert_not_called()

    def test_overlay_uses_explicit_same_package_feature_entry(self):
        with mock.patch.object(cli.VmCli, "control", side_effect=[
                {"running": True}, {"overlayGranted": True}]), \
             mock.patch.object(cli.VmCli, "shell", return_value=subprocess.CompletedProcess(
                 [], 0, stdout=b"Complete", stderr=b"")) as shell, \
             contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["--adb", "adb", "--package", "com.antutu.ABenchMark", "fusion", "overlay"]), 0)
        self.assertIn("com.antutu.ABenchMark/org.windowsios.android.FusionLaunchActivity", shell.call_args.args)

    def test_live_status_reads_private_file_without_guest_credentials(self):
        with mock.patch.object(cli.VmCli, "run", return_value=subprocess.CompletedProcess(
                [], 0, stdout=b'{"receivedFrames":12}')) as run, \
             contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(cli.main(["--adb", "adb", "fusion", "windows"]), 0)
        self.assertEqual(json.loads(output.getvalue()), {"receivedFrames": 12})
        self.assertIn("files/fusion-live/status.json", run.call_args.args)

    def test_grant_overlay_requires_app_permission_confirmation(self):
        with mock.patch.object(cli.VmCli, "shell"), \
             mock.patch.object(cli.VmCli, "control", return_value={"overlayGranted": False}):
            with self.assertRaisesRegex(RuntimeError, "not granted"):
                cli.main(["--adb", "adb", "permissions", "--grant-overlay"])

    def test_update_is_not_verified_until_new_version_is_online(self):
        responses = [{ "exit_code": 0 }, ConnectionResetError("service restarted"),
                     { "online": True, "agent_version": "1.5.1" },
                     { "online": True, "agent_version": "1.5.2" }]
        with mock.patch.object(cli.VmCli, "guest", side_effect=responses) as guest, \
             mock.patch.object(cli.time, "sleep"), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["--adb", "adb", "update-agent",
                                      "--expected-version", "1.5.2"]), 0)
        self.assertEqual([call.args[0] for call in guest.call_args_list],
                         ["update", "status", "status", "status"])

    def test_update_verification_timeout_is_failure(self):
        with mock.patch.object(cli.VmCli, "guest", side_effect=[
                {"exit_code": 0}, {"online": False, "agent_version": "1.5.2"}]), \
             mock.patch.object(cli.time, "monotonic", side_effect=[0, 91]):
            with self.assertRaisesRegex(RuntimeError, "did not come online"):
                cli.main(["--adb", "adb", "update-agent", "--expected-version", "1.5.2"])

    def test_nondefault_package_and_unicode_request(self):
        calls = []
        response = json.dumps({"data": {"state": "ready"}}).encode()

        def run(command, **kwargs):
            calls.append((command, kwargs))
            return subprocess.CompletedProcess(command, 0, stdout=response if "exec-out" in command else b"", stderr=b"")

        with mock.patch.object(cli.subprocess, "run", side_effect=run):
            result = cli.VmCli(["adb", "-P", "5037"], "com.antutu.ABenchMark").control(
                {"action": "text", "text": "'中文'\n$(unsafe)"})
        self.assertEqual(result, {"state": "ready"})
        upload = next(kwargs["input"] for _, kwargs in calls if "input" in kwargs)
        self.assertEqual(json.loads(upload)["text"], "'中文'\n$(unsafe)")
        self.assertTrue(any("content://com.antutu.ABenchMark.vm-control" in command[-1] for command, _ in calls))
        self.assertTrue(any("rmdir" in command[-1] for command, _ in calls))

    def test_control_error_still_cleans_staging(self):
        calls = []

        def run(command, **kwargs):
            calls.append(command)
            return subprocess.CompletedProcess(command, 0,
                stdout=b'{"error":"VM paused"}' if "exec-out" in command else b"", stderr=b"")

        with mock.patch.object(cli.subprocess, "run", side_effect=run):
            with self.assertRaisesRegex(RuntimeError, "VM paused"):
                cli.VmCli(["adb"], "org.windowsios.android").control({"action": "key"})
        self.assertIn("rmdir", calls[-1][-1])

    def test_direct_launch_uses_explicit_debug_activity(self):
        calls = []

        def run(command, **kwargs):
            calls.append(command)
            return subprocess.CompletedProcess(command, 0,
                stdout=b'{"accepted":true}' if "exec-out" in command else b"", stderr=b"")

        with mock.patch.object(cli.subprocess, "run", side_effect=run):
            cli.VmCli(["adb"], "com.antutu.ABenchMark").control({"resumeSaved": True}, launch=True)
        command = next(command[-1] for command in calls if "am start" in command[-1])
        self.assertIn("com.antutu.ABenchMark/org.windowsios.android.AdbVmLaunchActivity", command)
        self.assertNotIn("input tap", command)

    def test_package_shell_injection_rejected(self):
        for name in ("x;id", "x/../../y", "bad package", "x\nid"):
            with self.assertRaises(ValueError):
                cli.VmCli(["adb"], name)

    def test_tap_releases_even_if_press_result_is_uncertain(self):
        calls = []

        def control(_self, request, launch=False):
            calls.append(request.copy())
            if request["down"]:
                raise RuntimeError("Connection interrupted after keydown")
            return {}

        with mock.patch.object(cli.VmCli, "control", control):
            with self.assertRaises(RuntimeError):
                cli.main(["--adb", "adb", "key", "0xe0", "tap"])
        self.assertEqual([item["down"] for item in calls], [True, False])

    def test_start_preserves_numeric_strings_and_gpu_protocol(self):
        with mock.patch.object(cli.VmCli, "control", return_value={"accepted": True}) as control:
            with contextlib.redirect_stdout(io.StringIO()):
                cli.main(["--adb", "adb", "start", "--memory", "4096", "--cores", "4", "--gpu", "neptune"])
        self.assertEqual(control.call_args.args[0]["memoryMiB"], "4096")
        self.assertEqual(control.call_args.args[0]["gpuProtocol"], "neptune")
        self.assertTrue(control.call_args.kwargs["launch"])

    def test_guest_credentials_do_not_enter_argv(self):
        token = "a" * 48
        calls = []

        def run(command, **kwargs):
            calls.append(command)
            if "exec-out" in command:
                output = token.encode()
            elif "forward" in command and "tcp:0" in command:
                output = b"12345\n"
            else:
                output = b""
            return subprocess.CompletedProcess(command, 0, stdout=output)

        fake_response = mock.MagicMock()
        fake_response.__enter__.return_value.read.return_value = b'{"online":true}'
        opener = mock.Mock()
        opener.open.return_value = fake_response
        with mock.patch.object(cli.subprocess, "run", side_effect=run), \
             mock.patch.object(cli.urllib.request, "build_opener", return_value=opener):
            self.assertEqual(cli.VmCli(["adb"], "com.antutu.ABenchMark").guest("status"), {"online": True})
        self.assertNotIn(token, json.dumps(calls))
        self.assertIn("--remove", calls[-1])


if __name__ == "__main__":
    unittest.main()
