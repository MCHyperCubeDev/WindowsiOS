"""Generate the private Neptune creation-control compatibility tag for a build."""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import struct

BACKENDS = ("libd3d11.so", "libdxgi.so", "libvkd3d-proton-d3d12.so",
            "libvkd3d-proton-d3d12core.so")
SOURCE_SUFFIXES = {".c", ".h", ".cpp", ".py"}


def fingerprint(source: Path, libraries: Path, api: int, cross_file: Path) -> int:
    digest = hashlib.sha256()

    def add(label: str, content: bytes) -> None:
        name = label.encode("utf-8")
        digest.update(struct.pack("<Q", len(name)))
        digest.update(name)
        digest.update(struct.pack("<Q", len(content)))
        digest.update(content)

    add("contract", b"neptune-creation-control-v1;arm64;release;thread-server;thread-worker")
    add("android-api", str(api).encode("ascii"))
    add("cross-file", cross_file.read_bytes())
    files = sorted((path for folder in (source / "src", source / "server")
                    for path in folder.rglob("*")
                    if path.is_file() and path.suffix in SOURCE_SUFFIXES),
                   key=lambda path: path.relative_to(source).as_posix())
    if not files or not (source / "src/neptune/npt_creation.h").is_file():
        raise ValueError("Neptune creation-control source tree is missing")
    for path in files:
        add(path.relative_to(source).as_posix(), path.read_bytes())
    for name in BACKENDS:
        add("backend/" + name, (libraries / name).read_bytes())
    # Zero means unsupported/unnegotiated in the renderer and must never be emitted.
    return int.from_bytes(digest.digest()[:8], "little") or 1


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--libraries", type=Path, required=True)
    parser.add_argument("--cross-file", type=Path, required=True)
    parser.add_argument("--api", type=int, required=True)
    args = parser.parse_args()
    tag = fingerprint(args.source, args.libraries, args.api, args.cross_file)
    print(f"-DNPT_CREATION_CONTRACT_TAG=0x{tag:016x}ULL")


if __name__ == "__main__":
    main()
