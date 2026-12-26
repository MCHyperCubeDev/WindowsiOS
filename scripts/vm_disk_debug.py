"""Operate on the stopped WindowsiOS VM's partitions through the Android debug app."""

import argparse
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import uuid

from vm_display_debug import PACKAGE, ROOT


def remote_disk(adb, request, local, package=PACKAGE):
    token = uuid.uuid4().hex
    work = f"cache/vm-disk-{token}"
    run_as = ["run-as", package]

    def shell(*args, **kwargs):
        return subprocess.run(adb + ["shell", "-T", shlex.join(args)], check=True, **kwargs)

    def upload(name, **kwargs):
        shell(*run_as, "sh", "-c", f"cat > {work}/{name}", **kwargs)

    action = request["action"]
    shell(*run_as, "mkdir", work)
    pending = False
    try:
        if action in {"put", "replace"}:
            if not local.is_file():
                raise RuntimeError(f"Input is not a file: {local}")
            request["bytes"] = local.stat().st_size
            staging = f"/data/local/tmp/vm-disk-{token}"
            try:
                subprocess.run(adb + ["push", str(local), staging], stdout=subprocess.DEVNULL, check=True)
                shell(*run_as, "sh", "-c", f"cat {staging} > {work}/data")
            finally:
                shell("rm", "-f", staging)
        upload("request.json", input=json.dumps(request).encode("utf-8"))
        pending = True
        call = shell("content", "call", "--uri", f"content://{package}.disk-debug",
                     "--method", "disk", "--arg", token, stdout=subprocess.PIPE)
        pending = False
        response = subprocess.run(adb + ["exec-out", *run_as, "cat", f"{work}/response.json"],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
        if response.returncode or not response.stdout:
            raise RuntimeError(call.stdout.decode("utf-8", errors="replace").strip() or "App did not answer.")
        result = json.loads(response.stdout)
        if "error" in result:
            raise RuntimeError(result["error"])
        if action == "get":
            with tempfile.NamedTemporaryFile(dir=local.resolve().parent, delete=False) as output:
                temporary = Path(output.name)
                try:
                    subprocess.run(adb + ["exec-out", *run_as, "cat", f"{work}/data"],
                                   stdout=output, check=True)
                    output.close()
                    if temporary.stat().st_size != result["data"]:
                        raise RuntimeError("Downloaded file size does not match.")
                    if sys.platform == "win32":
                        temporary.rename(local.resolve())
                    else:
                        local.resolve().hardlink_to(temporary)
                finally:
                    output.close()
                    temporary.unlink(missing_ok=True)
            return str(local)
        return result["data"]
    finally:
        if not pending:
            shell(*run_as, "rm", "-f", f"{work}/request.json", f"{work}/response.json", f"{work}/data")
            shell(*run_as, "rmdir", work)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", help="ADB executable path")
    parser.add_argument("--port", type=int, default=5038, help="ADB server port (default: 5038)")
    parser.add_argument("--serial", help="ADB device serial when more than one is connected")
    parser.add_argument("--package", choices=(PACKAGE, "com.antutu.ABenchMark"), default=PACKAGE)
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("partitions", help="list disk partitions")
    for name, help_text in {
        "ls": "list a directory", "get": "export a file", "put": "import a new file",
        "replace": "replace a file and keep the original in the same folder",
        "mkdir": "create a directory", "mv": "rename within the same directory",
        "rm": "delete a file or an empty directory",
    }.items():
        command = commands.add_parser(name, help=help_text)
        command.add_argument("partition", type=int, help="partition index from the partitions command")
        command.add_argument("path", help="absolute path within the partition, using /")
        if name in {"get", "put", "replace"}:
            command.add_argument("local", type=Path, help="local file path")
        if name == "mv":
            command.add_argument("destination", help="absolute destination in the same directory")
    options = vars(parser.parse_args())
    bundled = ROOT / ".cache/android/sdk/platform-tools" / ("adb.exe" if sys.platform == "win32" else "adb")
    executable = options.pop("adb") or (str(bundled) if bundled.is_file() else shutil.which("adb"))
    if not executable:
        parser.error("ADB not found. Use --adb.")
    adb = [executable, "-P", str(options.pop("port"))]
    if serial := options.pop("serial"):
        adb += ["-s", serial]
    local = options.pop("local", None)
    package = options.pop("package")
    try:
        result = remote_disk(adb, options, local, package)
        print(json.dumps(result, ensure_ascii=False, indent=2))
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as failure:
        parser.exit(1, f"{failure}\n")


if __name__ == "__main__":
    main()
