"""Exercise the real Windows host IPC with a read-only ISO and no system disk."""
import argparse
import ctypes
from ctypes import wintypes
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import time
import uuid

parser = argparse.ArgumentParser()
parser.add_argument("--host", required=True)
parser.add_argument("--firmware", required=True)
parser.add_argument("--iso", default="")
parser.add_argument("--output", required=True)
parser.add_argument("--seconds", type=int, default=120)
parser.add_argument("--ram-mib", type=int, default=1024)
parser.add_argument("--jit-mib", type=int, default=64)
parser.add_argument("--menu", action="store_true")
parser.add_argument("--boot-key", action="store_true")
parser.add_argument("--input-check", action="store_true",
                    help="Navigate UEFI with USB Down, Enter and Escape; save each resulting frame")
args = parser.parse_args()
if args.input_check and (not args.menu or args.seconds < 50):
    parser.error("--input-check requires --menu and --seconds >= 50")
output = Path(args.output).resolve()
output.mkdir(parents=True, exist_ok=True)
kernel = ctypes.WinDLL("kernel32", use_last_error=True)
kernel.CreateMutexW.argtypes = (ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR)
kernel.CreateMutexW.restype = wintypes.HANDLE
kernel.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
kernel.WaitForSingleObject.restype = wintypes.DWORD
kernel.ReleaseMutex.argtypes = (wintypes.HANDLE,)
kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
name = "Local\\WindowsiOS-test-" + uuid.uuid4().hex
frame_offset = 267392
channel = mmap.mmap(-1, frame_offset + 4096*4096*4, tagname=name)
mutex = kernel.CreateMutexW(None, False, name + "-mutex")
assert mutex, ctypes.get_last_error()
struct.pack_into("<II", channel, 0, 0x4D564957, 1)
vars_path = output / "UEFI_VARS.fd"
vars_path.touch(exist_ok=True)
command = [str(Path(args.host).resolve()), str(Path(args.firmware).resolve()), str(vars_path),
           str(Path(args.iso).resolve()) if args.iso else "", name, name + "-mutex",
           str(os.getpid()), "menu" if args.menu else "boot",
           "--ram-mib", str(args.ram_mib), "--jit-mib", str(args.jit_mib)]
with (output / "host.log").open("wb") as log:
    process = subprocess.Popen(command, stdout=log, stderr=log)
    started = time.monotonic()
    history, latest_log, capture, next_key, boot_down = [], "", None, 0, False
    key_schedule = [(32, 0x51, 1), (32.5, 0x51, 0),
                    (35, 0x28, 1), (35.5, 0x28, 0),
                    (41, 0x29, 1), (41.5, 0x29, 0)] if args.input_check else []
    checkpoint_schedule = [(34, "down"), (39, "enter"), (45, "escape")] if args.input_check else []
    checkpoints = {}
    try:
        while time.monotonic() - started < args.seconds:
            assert kernel.WaitForSingleObject(mutex, 2000) in (0, 0x80)
            try:
                magic, version, state, exit_code = struct.unpack_from("<IIII", channel)
                pc, uptime, frames = struct.unpack_from("<QQQ", channel, 16)
                width, height, stride, fourcc, length = struct.unpack_from("<IIIII", channel, 48)
                assert magic == 0x4D564957 and version == 1 and length < 262144
                latest_log = channel[5248:5248+length].decode("utf-8", errors="replace")
                if width and height and stride >= width*4 and stride*height <= 4096*4096*4:
                    capture = width, height, stride, fourcc, bytes(channel[frame_offset:frame_offset+stride*height])
                elapsed = time.monotonic() - started
                if key_schedule and elapsed >= key_schedule[0][0]:
                    head, tail = struct.unpack_from("<II", channel, 68)
                    if (head-tail) % 2**32 < 250:
                        _, usage, pressed = key_schedule.pop(0)
                        struct.pack_into("<IIIII", channel, 128+(head % 256)*20,
                                         1, usage, pressed, 0, 0)
                        struct.pack_into("<I", channel, 68, (head+1) % 2**32)
                if checkpoint_schedule and elapsed >= checkpoint_schedule[0][0] and capture:
                    _, label = checkpoint_schedule.pop(0)
                    checkpoints[label] = capture
                if args.boot_key and 'starting Boot' in latest_log and 'CD-ROM' in latest_log:
                    if time.monotonic() >= next_key and (uptime < 35000 or boot_down):
                        head, tail = struct.unpack_from("<II", channel, 68)
                        if (head-tail) % 2**32 < 250:
                            boot_down = not boot_down
                            struct.pack_into("<IIIII", channel, 128+(head % 256)*20, 1, 0x2C, int(boot_down), 0, 0)
                            struct.pack_into("<I", channel, 68, (head+1) % 2**32)
                        next_key = time.monotonic()+0.5
            finally:
                kernel.ReleaseMutex(mutex)
            snapshot = dict(seconds=round(time.monotonic()-started, 2), state=state, pc=hex(pc),
                            uptime_ms=uptime, copies=frames, width=width, height=height, exit_code=exit_code)
            history.append(snapshot)
            if len(history) % 20 == 1:
                print(json.dumps(snapshot), flush=True)
            if process.poll() is not None:
                break
            time.sleep(0.25)
    finally:
        assert kernel.WaitForSingleObject(mutex, 2000) in (0, 0x80)
        struct.pack_into("<I", channel, 76, 1)
        kernel.ReleaseMutex(mutex)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        assert kernel.WaitForSingleObject(mutex, 2000) in (0, 0x80)
        try:
            length = struct.unpack_from("<I", channel, 64)[0]
            latest_log = channel[5248:5248+length].decode("utf-8", errors="replace")
            state, exit_code = struct.unpack_from("<II", channel, 8)
        finally:
            kernel.ReleaseMutex(mutex)
        (output / "native.log").write_text(latest_log, encoding="utf-8")
        (output / "result.json").write_text(json.dumps(dict(
            command=command, history=history, process_exit=process.returncode,
            state=state, exit_code=exit_code, framebuffer=capture is not None,
            writable_system_disk=False), indent=2), encoding="utf-8")
        if capture:
            from PIL import Image
            for label, frame in {"framebuffer": capture, **checkpoints}.items():
                width, height, stride, fourcc, pixels = frame
                assert fourcc in (0x34325258, 0x34325241, 0x34324258, 0x34324241), hex(fourcc)
                image = Image.frombytes("RGB", (width, height), pixels, "raw",
                                        "BGRX" if fourcc in (0x34325258, 0x34325241) else "RGBX", stride)
                image.save(output / f"{label}.png")
        channel.close()
        kernel.CloseHandle(mutex)
assert f"RAM={args.ram_mib} MiB" in latest_log
assert f"TCG code cache requested={args.jit_mib} MiB actual={args.jit_mib} MiB" in latest_log
assert state == 2 and process.returncode == 0, (state, process.returncode)
assert capture is not None, "No real framebuffer was produced"
if args.input_check:
    assert set(checkpoints) == {"down", "enter", "escape"}, "Missing keyboard checkpoints"
    assert checkpoints["enter"] != checkpoints["down"], "Enter did not open the selected submenu"
    assert checkpoints["escape"] == checkpoints["down"], "USB Escape did not restore the selected parent menu"
    print("PASS: USB Down, Enter opens submenu, Escape returns to identical parent-menu pixels")
print("PASS: configured RAM and real JIT cache, native log IPC, framebuffer and cooperative stop; no writable guest disk")
