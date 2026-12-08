"""Prepare a pinned userspace-only runtime ZIP; never execute or install modules."""
import hashlib
import json
import re
from pathlib import Path, PurePosixPath
import tarfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
COMMIT = "c4998e150a08f0e60d141591fd63ea0010eb4f75"
BASE = f"https://raw.githubusercontent.com/Droid-VM/DroidVM-Prebuilts/{COMMIT}/"
CACHE = ROOT / ".cache/android/gunyah-runtime"
ARCHIVE_BLOB = "63cd3160c781d77d175221a2ef520f12a774a9ec"
MANIFEST_BLOB = "3990bdd3789e3ef5acc60d8019e0069efc3bb5a2"


def blob(data):
    return hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest()


def selected(name):
    return name in ("usr/bin/crosvm", "usr/share/droidvm/edk2-gunyah.fd") or bool(
        re.fullmatch(r"usr/lib/[A-Za-z0-9_+.-]+\.so(?:\.[0-9]+)*", name)
    )


def main():
    CACHE.mkdir(parents=True, exist_ok=True)
    for file, expected in (("prebuilt-arm64-v8a.json", MANIFEST_BLOB),
                           ("prebuilt-arm64-v8a.tar.xz", ARCHIVE_BLOB)):
        destination = CACHE / file
        if not destination.exists():
            with urllib.request.urlopen(BASE + file, timeout=60) as response:
                destination.write_bytes(response.read())
        if blob(destination.read_bytes()) != expected:
            raise ValueError("Pinned Git blob mismatch: " + file)
    manifest = json.loads((CACHE / "prebuilt-arm64-v8a.json").read_text(encoding="utf-8"))
    hashes = {entry["file"]: entry["sha256"] for entry in manifest["hash"]}
    entries = {}
    output = ROOT / "build/android/gunyah-crosvm-runtime-userspace.zip"
    output.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(CACHE / "prebuilt-arm64-v8a.tar.xz", "r:xz") as archive, \
            zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as target:
        for member in archive:
            name = member.name.removeprefix("./")
            path = PurePosixPath(name)
            if path.is_absolute() or ".." in path.parts:
                raise ValueError("Invalid archive path: " + name)
            if not selected(name) or not member.isfile():
                continue
            data = archive.extractfile(member).read()
            digest = hashlib.sha256(data).hexdigest()
            if hashes.get(name) != digest or name in entries:
                raise ValueError("Unverified or duplicate entry: " + name)
            entries[name] = digest
            target.writestr(name, data)
    required = {"usr/bin/crosvm", "usr/share/droidvm/edk2-gunyah.fd"}
    if not required.issubset(entries) or not any(name.startswith("usr/lib/") for name in entries):
        raise ValueError("Missing required runtime artifacts")
    # This small allowlist is compiled into the app; imported ZIP content must match it.
    assets = ROOT / "android/app/src/main/assets/gunyah-runtime-manifest.json"
    assets.write_text(json.dumps({"commit": COMMIT, "backend": "crosvm", "layout": 2,
                                  "files": entries}, indent=2) + "\n", encoding="utf-8")
    print(f"Verified {len(entries)} userspace files: {output}")
    print("Excluded all kernel modules, root-manager binaries and global setup scripts.")
    print("Hashes establish archive identity, not stock-kernel or firmware/driver compatibility.")


if __name__ == "__main__":
    main()
