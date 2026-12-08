"""Control WindowsiOS over ADB: VM lifecycle, guest commands, input, capture and fusion."""

import argparse
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import time
import urllib.request
import urllib.error
import uuid
import threading
import http.server

ROOT = Path(__file__).resolve().parents[1]


class VmCli:
    def __init__(self, adb, package):
        if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_.]+", package):
            raise ValueError("Invalid Android package")
        self.adb = adb
        self.package = package

    def run(self, *args, **kwargs):
        return subprocess.run(self.adb + list(args), check=True, **kwargs)

    def shell(self, *args, **kwargs):
        return self.run("shell", "-T", shlex.join(args), **kwargs)

    def control(self, request, launch=False):
        token = uuid.uuid4().hex
        work = f"cache/vm-control-{token}"
        self.shell("run-as", self.package, "mkdir", work, stdout=subprocess.DEVNULL)
        try:
            self.shell("run-as", self.package, "sh", "-c", f"cat > {work}/request.json",
                       input=json.dumps(request, ensure_ascii=False).encode("utf-8"), stdout=subprocess.DEVNULL)
            if launch:
                result = self.shell("am", "start", "-W", "-n",
                    f"{self.package}/org.windowsios.android.AdbVmLaunchActivity",
                    "--es", "request", token, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            else:
                result = self.shell("content", "call", "--uri", f"content://{self.package}.vm-control",
                    "--method", "control", "--arg", token, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            deadline = time.monotonic() + 30
            while True:
                reply = subprocess.run(self.adb + ["exec-out", "run-as", self.package,
                    "cat", f"{work}/response.json"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                if not reply.returncode and reply.stdout:
                    value = json.loads(reply.stdout)
                    if "error" in value:
                        raise RuntimeError(value["error"])
                    return value.get("data", value)
                if time.monotonic() >= deadline:
                    raise RuntimeError("No control response; install the CLI-enabled debug APK. " +
                        result.stdout.decode("utf-8", errors="replace").strip() +
                        result.stderr.decode("utf-8", errors="replace").strip())
                time.sleep(0.2)
        finally:
            self.shell("run-as", self.package, "rm", "-f", f"{work}/request.json",
                       f"{work}/response.json", f"{work}/response.tmp", stdout=subprocess.DEVNULL)
            self.shell("run-as", self.package, "rmdir", work, stdout=subprocess.DEVNULL)

    def guest(self, action, command="", shell="powershell", timeout=120):
        # Credentials stay in memory and never enter the host command line or output.
        token = self.run("exec-out", "run-as", self.package, "cat", "files/guest-debug/token.txt",
                         stdout=subprocess.PIPE).stdout.decode("utf-8").strip()
        if not re.fullmatch(r"[a-f0-9]{48}", token):
            raise RuntimeError("Invalid or missing guest bridge credentials")
        port = self.run("forward", "tcp:0", "tcp:8769", stdout=subprocess.PIPE).stdout.decode().strip()
        base = f"http://127.0.0.1:{int(port)}"
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

        def call(method, path, body=None):
            data = None if body is None else json.dumps(body).encode("utf-8")
            request = urllib.request.Request(base + path, data=data, method=method,
                headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"})
            with opener.open(request, timeout=15) as response:
                return json.loads(response.read())

        try:
            if action == "status":
                return call("GET", "/status")
            task = call("POST", "/queue", {"shell": "update" if action == "update" else shell,
                "command": command, "timeout_seconds": timeout})
            deadline = time.monotonic() + timeout + 30
            while time.monotonic() < deadline:
                try:
                    result = call("GET", "/result/" + task["id"])
                    if result.get("exit_code") != 0 or result.get("timed_out"):
                        raise RuntimeError(json.dumps(result, ensure_ascii=False))
                    return result
                except urllib.error.HTTPError as error:
                    if error.code != 404:
                        raise
                time.sleep(0.5)
            raise TimeoutError("Guest task timed out: " + task["id"])
        finally:
            self.run("forward", "--remove", "tcp:" + port, stdout=subprocess.DEVNULL)

    def put(self, source, destination):
        source = Path(source).resolve()
        if not source.is_file() or not destination or "\0" in destination:
            raise ValueError("Invalid source or destination")
        route = "/" + uuid.uuid4().hex

        class OneFile(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path != route:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header("Content-Length", str(source.stat().st_size))
                self.end_headers()
                with source.open("rb") as data:
                    shutil.copyfileobj(data, self.wfile)

            def log_message(self, *_):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), OneFile)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        remote_port = None
        try:
            remote_port = self.run("reverse", "tcp:0", f"tcp:{server.server_port}",
                                   stdout=subprocess.PIPE).stdout.decode().strip()
            url = f"http://10.0.2.2:{int(remote_port)}{route}"
            escaped = destination.replace("'", "''")
            command = f"& curl.exe --fail --silent --show-error --max-time 90 --output '{escaped}' '{url}'; exit $LASTEXITCODE"
            return self.guest("exec", command, "powershell", 120)
        finally:
            if remote_port:
                self.run("reverse", "--remove", "tcp:" + remote_port, stdout=subprocess.DEVNULL)
            server.shutdown()
            server.server_close()


def parser():
    value = argparse.ArgumentParser(description=__doc__)
    value.add_argument("--adb")
    value.add_argument("--port", type=int, default=5037, help="ADB server port")
    value.add_argument("--serial")
    value.add_argument("--package", default="org.windowsios.android")
    commands = value.add_subparsers(dest="action", required=True)
    start = commands.add_parser("start", help="start directly through the debug launch entry, without UI automation")
    start.add_argument("--memory", dest="memoryMiB")
    start.add_argument("--cores")
    start.add_argument("--jit", dest="jitMiB")
    start.add_argument("--gpu", dest="gpuProtocol", choices=("neptune", "venus"))
    start.add_argument("--firmware-only", dest="firmwareOnly", action="store_true")
    start.add_argument("--resume-saved", dest="resumeSaved", action="store_true")
    for name in ("status", "pause", "resume", "save", "power", "stop", "release-input"):
        commands.add_parser(name)
    commands.add_parser("guest-status")
    update = commands.add_parser("update-agent")
    update.add_argument("--expected-version", help="wait for this online agent version after scheduling")
    update.add_argument("--wait", type=int, default=90, help="version verification timeout in seconds")
    commands.add_parser("shutdown", help="request a normal Windows shutdown through the guest service")
    put = commands.add_parser("put", help="upload a file into the running guest over an ADB reverse tunnel")
    put.add_argument("source", type=Path)
    put.add_argument("destination", help="absolute Windows file path; parent directory must exist")
    for name in ("exec", "launch"):
        command = commands.add_parser(name)
        text = command.add_mutually_exclusive_group(required=True)
        text.add_argument("--command")
        text.add_argument("--file", type=Path)
        command.add_argument("--shell", choices=("cmd", "powershell", "interactive"), default="powershell")
        command.add_argument("--timeout", type=int, default=120)
    key = commands.add_parser("key")
    key.add_argument("usage", type=lambda text: int(text, 0), help="USB HID usage, decimal or 0x...")
    key.add_argument("state", choices=("down", "up", "tap"))
    text = commands.add_parser("text", help="type US HID text; Unicode can be sent by guest exec")
    text.add_argument("text")
    pointer = commands.add_parser("pointer")
    pointer.add_argument("x", type=float, help="normalized coordinate 0..1")
    pointer.add_argument("y", type=float, help="normalized coordinate 0..1")
    pointer.add_argument("--buttons", type=int, default=0)
    pointer.add_argument("--wheel", type=int, default=0)
    screen = commands.add_parser("screen")
    screen.add_argument("id", type=int)
    fusion = commands.add_parser("fusion")
    fusion.add_argument("operation", choices=("status", "enable", "disable", "probe", "overlay", "desktop", "windows", "arrange"),
                        default="status", nargs="?")
    capture = commands.add_parser("capture", help="capture existing framebuffer outputs without UI automation")
    capture.add_argument("--output", type=Path, default=ROOT / "build/android/cli-capture")
    disk = commands.add_parser("disk", help="offline partitions/files via the existing disk CLI")
    disk.add_argument("disk_args", nargs=argparse.REMAINDER)
    permission = commands.add_parser("permissions", help="query or grant overlay access through ADB")
    permission.add_argument("--grant-overlay", action="store_true")
    return value


def main(argv=None):
    args = parser().parse_args(argv)
    bundled = ROOT / ".cache/android/sdk/platform-tools" / ("adb.exe" if sys.platform == "win32" else "adb")
    executable = args.adb or (str(bundled) if bundled.is_file() else shutil.which("adb"))
    if not executable:
        raise RuntimeError("ADB not found")
    adb = [executable, "-P", str(args.port)]
    if args.serial:
        adb += ["-s", args.serial]
    cli = VmCli(adb, args.package)
    action = args.action
    if action in {"exec", "launch"}:
        command = args.command if args.command is not None else args.file.read_text(encoding="utf-8-sig")
        if not 1 <= args.timeout <= 600:
            raise ValueError("Timeout must be 1..600 seconds")
        result = cli.guest("exec", command, "launch" if action == "launch" else args.shell, args.timeout)
    elif action == "guest-status":
        result = cli.guest("status")
    elif action == "update-agent":
        if not 1 <= args.wait <= 600:
            raise ValueError("Update wait must be 1..600 seconds")
        result = cli.guest("update")
        if args.expected_version:
            deadline = time.monotonic() + args.wait
            while True:
                try:
                    status = cli.guest("status")
                except (OSError, RuntimeError, subprocess.CalledProcessError):
                    # A service/APK restart can interrupt the status connection.
                    status = {}
                if status.get("online") and status.get("agent_version") == args.expected_version:
                    result = {"scheduled": result, "verified": status}
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError("Update was scheduled but expected agent version did not come online: " +
                                       args.expected_version)
                time.sleep(1)
    elif action == "shutdown":
        result = cli.guest("exec", "shutdown.exe /s /t 0", "cmd", 30)
    elif action == "put":
        result = cli.put(args.source, args.destination)
    elif action == "fusion" and args.operation in {"overlay", "desktop", "windows", "arrange"}:
        if args.operation != "windows":
            if args.operation == "overlay":
                if not cli.control({"action": "status"}).get("running"):
                    raise RuntimeError("Start the VM before opening floating windows")
                if not cli.control({"action": "permissions"}).get("overlayGranted"):
                    raise RuntimeError("Grant overlay permission before opening floating windows")
            launch = cli.shell("am", "start", "-W", "-n", f"{args.package}/org.windowsios.android.FusionLaunchActivity",
                "--es", "operation", args.operation, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if b"Error" in launch.stdout or b"Error" in launch.stderr:
                raise RuntimeError((launch.stdout + launch.stderr).decode("utf-8", errors="replace"))
        if args.operation == "windows":
            result = json.loads(cli.run("exec-out", "run-as", args.package, "cat", "files/fusion-live/status.json",
                                       stdout=subprocess.PIPE).stdout)
        else:
            result = {"accepted": True, "operation": args.operation}
    elif action in {"capture", "disk"}:
        script = [sys.executable, str(ROOT / ("scripts/vm_display_debug.py" if action == "capture" else "scripts/vm_disk_debug.py")),
            "--adb", executable, "--port", str(args.port), "--package", args.package]
        script += ["--outputs", "--output", str(args.output)] if action == "capture" else args.disk_args
        if args.serial:
            script += ["--serial", args.serial]
        subprocess.run(script, check=True)
        return 0
    else:
        request = {"action": action}
        if action == "permissions" and args.grant_overlay:
            cli.shell("appops", "set", args.package, "SYSTEM_ALERT_WINDOW", "allow", stdout=subprocess.DEVNULL)
        if action == "start":
            for key in ("memoryMiB", "cores", "jitMiB", "gpuProtocol", "firmwareOnly", "resumeSaved"):
                item = getattr(args, key)
                if item is not None:
                    request[key] = item
        elif action == "key":
            request.update(usage=args.usage, down=args.state != "up")
        elif action == "text":
            request["text"] = args.text
        elif action == "pointer":
            request.update(x=args.x, y=args.y, buttons=args.buttons, wheel=args.wheel)
        elif action == "screen":
            request["id"] = args.id
        elif action == "fusion":
            if args.operation in {"enable", "disable", "probe"}:
                request["enabled"] = args.operation != "disable"
            if args.operation == "probe":
                request["probe"] = True
        if action == "key" and args.state == "tap":
            try:
                result = cli.control(request)
                time.sleep(0.08)
            finally:
                cli.control(dict(request, down=False))
        else:
            result = cli.control(request, launch=action == "start")
        if action == "permissions" and args.grant_overlay and not result.get("overlayGranted"):
            raise RuntimeError("Overlay access was not granted; install an APK declaring SYSTEM_ALERT_WINDOW and retry")
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1)
