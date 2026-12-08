import argparse
import fcntl
import hashlib
import pathlib
import shutil
import struct
import subprocess
import tempfile
import time


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").digest()


def run(arguments, **options):
    result = subprocess.run([str(argument) for argument in arguments],
                            input=b"y\n", stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **options)
    if result.returncode:
        raise AssertionError(result.stdout.decode("utf-8", errors="replace"))
    return result.stdout


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--volume", type=pathlib.Path, required=True)
    parser.add_argument("--files", type=pathlib.Path, required=True)
    parser.add_argument("--resizer", type=pathlib.Path, required=True)
    options = parser.parse_args()
    offset, original_size, maximum = 4 << 20, options.volume.stat().st_size, 96 << 20
    with tempfile.TemporaryDirectory(prefix="resize-test-", dir=options.volume.parent) as temporary:
        directory = pathlib.Path(temporary)
        sparse_probe = directory / "sparse-probe"
        with sparse_probe.open("wb") as probe:
            probe.truncate(8 << 20)
        sparse_supported = sparse_probe.stat().st_blocks < sparse_probe.stat().st_size // 512
        if not sparse_supported:
            print("INFO: host filesystem does not expose sparse allocation; byte-copy and cancellation checks remain enabled")
        payload = directory / "payload.bin"
        payload.write_bytes(bytes(range(256)) * 12289 + b"preserve these bytes")
        for target in (24 << 20, 96 << 20):
            image = directory / f"disk-{target}.img"
            with image.open("wb") as destination, options.volume.open("rb") as source:
                destination.truncate(offset + maximum + 4096)
                destination.write(b"\xa5" * 4096)
                destination.seek(offset)
                shutil.copyfileobj(source, destination)
                destination.seek(offset + maximum)
                destination.write(b"\x5a" * 4096)
            run([options.files, "import", image, offset, original_size, "/preserve.bin", payload])
            original_hash = digest(image)
            copied = directory / f"backup-{target}.img"
            run([options.files, "copy", image, copied])
            assert digest(copied) == original_hash, "sparse backup contents differ"
            if sparse_supported:
                assert copied.stat().st_blocks < copied.stat().st_size // 512, "sparse backup reserved every byte"
            rejected_copy = subprocess.run([str(argument) for argument in
                                           [options.files, "copy", image, copied]],
                                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            assert rejected_copy.returncode != 0 and digest(copied) == original_hash
            cancelled_copy = directory / f"cancelled-{target}.img"
            rejected_copy = subprocess.run([str(argument) for argument in
                                           [options.files, "copy-cancel", image, cancelled_copy]],
                                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            assert rejected_copy.returncode != 0 and not cancelled_copy.exists(), "partial backup leaked"
            run([options.files, "resize", options.resizer, image, offset,
                 max(original_size, target), target, "check", directory / "preflight.log"])
            assert digest(image) == original_hash
            with pathlib.Path(str(image) + ".lock").open("r+b") as lock:
                fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
                arguments = [options.resizer, image, offset, max(original_size, target), target]
                run(arguments + ["check", lock.fileno()], pass_fds=(lock.fileno(),))
                assert digest(image) == original_hash, "dry run changed disk bytes"
                run(arguments + ["resize", lock.fileno()], pass_fds=(lock.fileno(),))
                resized_hash = digest(image)
                rejected = subprocess.run(
                    [str(argument) for argument in arguments + ["check", lock.fileno()]],
                    pass_fds=(lock.fileno(),), input=b"y\n", stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                assert rejected.returncode != 0, "dirty volume was accepted for another resize"
                assert digest(image) == resized_hash, "rejected operation changed disk bytes"
            with image.open("rb") as source:
                assert source.read(4096) == b"\xa5" * 4096
                source.seek(offset + maximum)
                assert source.read(4096) == b"\x5a" * 4096
                source.seek(offset + 40)
                sectors, = struct.unpack("<Q", source.read(8))
                assert target - (1 << 20) < sectors * 512 < target
            exported = directory / f"export-{target}.bin"
            run([options.files, "export", image, offset, target, "/preserve.bin", exported])
            assert digest(payload) == digest(exported), "file contents changed during NTFS resize"
            run([options.files, "import", image, offset, target, "/offline.bin", payload])
            run([options.files, "export", image, offset, target, "/offline.bin", exported])
            assert digest(payload) == digest(exported), "offline import into dirty NTFS failed"
        helper = directory / "hold-lock.py"
        marker, release = directory / "helper-ready", directory / "release-helper"
        helper.write_text(
            "#!/usr/bin/python3\nimport os, pathlib, sys, time\n"
            "os.fstat(int(sys.argv[6]))\n"
            f"pathlib.Path({str(marker)!r}).touch()\n"
            f"while not pathlib.Path({str(release)!r}).exists(): time.sleep(0.02)\n",
            encoding="utf-8")
        helper.chmod(0o700)
        parent = subprocess.Popen([str(argument) for argument in
                                   [options.files, "resize", helper, image, offset, original_size,
                                    original_size, "check", directory / "lock.log"]])
        try:
            deadline = time.monotonic() + 10
            while not marker.exists() and time.monotonic() < deadline:
                time.sleep(0.02)
            assert marker.exists(), "helper did not inherit lock descriptor"
            parent.kill()
            parent.wait(timeout=5)
            with pathlib.Path(str(image) + ".lock").open("r+b") as lock:
                try:
                    fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                    raise AssertionError("helper lost its lock when parent exited")
                except BlockingIOError:
                    pass
                release.touch()
                deadline = time.monotonic() + 5
                while True:
                    try:
                        fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                        break
                    except BlockingIOError:
                        assert time.monotonic() < deadline
                        time.sleep(0.02)
        finally:
            release.touch()
            if parent.poll() is None:
                parent.kill()
                parent.wait(timeout=5)
    print("PASS: NTFS shrink/grow, data preservation, offline import into dirty NTFS, dirty resize refusal, backups and inherited lock")


if __name__ == "__main__":
    main()
