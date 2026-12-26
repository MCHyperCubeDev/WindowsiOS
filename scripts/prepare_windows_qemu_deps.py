"""Prepare an isolated, hash-locked MinGW dependency prefix for the desktop QEMU build."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
import json
import re
import shutil
import subprocess
import tarfile
import urllib.request

root = Path(__file__).resolve().parent.parent
cache = root / ".cache/desktop/qemu-dependencies"
cache.mkdir(parents=True, exist_ok=True)
repository = "https://repo.msys2.org/mingw/mingw64/"
lock_path = cache / "packages.lock.json"
seven_zip = shutil.which("7z.exe")
if not seven_zip:
    raise SystemExit("7-Zip/NanaZip is required to unpack MSYS2 Zstandard archives.")

if lock_path.exists():
    packages = json.loads(lock_path.read_text(encoding="utf-8"))["packages"]
else:
    index_path = cache / "mingw64.db"
    if not index_path.exists():
        urllib.request.urlretrieve(repository + "mingw64.db", index_path)
    unpacked = cache / "db"
    subprocess.run([seven_zip, "x", str(index_path), "-o" + str(unpacked), "-y", "-bso0", "-bsp0"], check=True)
    index = {}
    with tarfile.open(unpacked / "mingw64") as archive:
        for member in archive:
            if not member.name.endswith("/desc"):
                continue
            blocks = archive.extractfile(member).read().decode().strip().split("\n\n")
            item = {block.split("\n")[0].strip("%"): block.split("\n")[1:] for block in blocks}
            index[item["NAME"][0]] = item
    pending = ["mingw-w64-x86_64-" + name for name in
               ("glib2", "pixman", "zlib", "pkgconf", "libepoxy")]
    # These are GLib's build-tool interpreters; this workspace already supplies Python.
    provided = {"mingw-w64-x86_64-python", "mingw-w64-x86_64-python-packaging"}
    selected = {}
    while pending:
        name = pending.pop()
        if name in selected or name in provided:
            continue
        if name not in index:
            raise RuntimeError(f"Missing package in MSYS2 index: {name}")
        item = index[name]
        selected[name] = {
            "name": name, "version": item["VERSION"][0],
            "filename": item["FILENAME"][0], "sha256": item["SHA256SUM"][0],
        }
        pending.extend(re.split(r"[<>=]", dep)[0] for dep in item.get("DEPENDS", []))
    packages = sorted(selected.values(), key=lambda item: item["name"])
    lock_path.write_text(json.dumps({
        "repository": repository, "indexSha256": sha256(index_path.read_bytes()).hexdigest(),
        "providedByWorkspace": sorted(provided), "packages": packages,
    }, indent=2) + "\n", encoding="utf-8")


def download(item):
    path = cache / item["filename"]
    if not path.exists():
        urllib.request.urlretrieve(repository + item["filename"], path)
    if sha256(path.read_bytes()).hexdigest() != item["sha256"]:
        raise RuntimeError(f"Package hash mismatch: {path.name}")
    return path


with ThreadPoolExecutor(max_workers=4) as workers:
    archives = list(workers.map(download, packages))
prefix = cache / "sysroot"
for package, path in zip(packages, archives):
    target = cache / "unpacked" / path.name
    subprocess.run([seven_zip, "x", str(path), "-o" + str(target), "-y", "-bso0", "-bsp0"], check=True)
    tar_path, = target.glob("*.tar")
    with tarfile.open(tar_path) as archive:
        members = [member for member in archive if member.name.startswith("mingw64/")]
        archive.extractall(prefix, members=members, filter="data")
    print(f"Prepared {package['name']} {package['version']}", flush=True)
print(f"Dependency prefix: {prefix / 'mingw64'}")
