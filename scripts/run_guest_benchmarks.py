"""Deploy native ARM64 benchmarks through the existing WinanVMAgent and save each result."""
import argparse
import base64
import csv
import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import sys
import time
import urllib.error
import urllib.request
import uuid

ROOT = Path(__file__).resolve().parents[1]
CASES = (
    "integer_dependency", "integer_independent", "float64", "simd_float32",
    "cache_read_256k", "memory_read_32m", "memory_copy_32m",
    "pointer_chase_4m", "page_chase_32m", "qpc_read", "atomic_single",
    "cpu_threads_1", "cpu_threads_2", "cpu_threads_4", "event_pingpong",
    "sleep_1ms", "sleep_10ms", "process_spawn",
    "file_cached_read_8m", "file_direct_read_8m", "file_write_flush_4k",
)


def save_json(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding="utf-8")
    temporary.replace(path)


def parse_samples(stdout, case):
    rows = [json.loads(line) for line in stdout.splitlines() if line.strip().startswith("{")]
    samples = [row for row in rows if row.get("type") == "sample"]
    if not samples or any(row.get("case") != case for row in samples):
        raise ValueError(f"{case}: missing samples or wrong case")
    for row in samples:
        if row.get("valid") is not True:
            raise ValueError(f"{case}: correctness or window response check failed")
        for name in ("seconds", "value", "work_units", "iterations"):
            value = row.get(name)
            if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value <= 0:
                raise ValueError(f"{case}: invalid {name}")
    if len({row.get("round") for row in samples}) != len(samples):
        raise ValueError(f"{case}: duplicate rounds")
    if len({(row.get("unit"), row.get("higher_is_better")) for row in samples}) != 1:
        raise ValueError(f"{case}: inconsistent metrics")
    return rows, samples


def summarize(case, samples, host_seconds):
    values = [row["value"] for row in samples]
    return {
        "case": case, "status": "ok", "rounds": len(samples),
        "median": statistics.median(values), "minimum": min(values), "maximum": max(values),
        "unit": samples[0]["unit"], "higher_is_better": samples[0]["higher_is_better"],
        "guest_seconds": sum(row["seconds"] for row in samples),
        "host_task_roundtrip_seconds": round(host_seconds, 3),
    }


class Bridge:
    def __init__(self, url, token):
        self.url, self.token = url.rstrip("/"), token
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def request(self, path, body=None):
        data = None if body is None else json.dumps(body).encode("utf-8")
        headers = {"Authorization": "Bearer " + self.token, "Content-Type": "application/json"}
        request = urllib.request.Request(self.url + path, data=data, headers=headers)
        with self.opener.open(request, timeout=15) as response:
            return json.load(response)

    def task(self, state, stage, shell, command, timeout, directory):
        tasks = state.setdefault("tasks", {})
        path = directory / f"{stage}-result.json"
        if path.exists():
            return json.loads(path.read_text(encoding="utf-8")), tasks[stage].get("host_seconds", 0)
        if stage not in tasks:
            # A timed-out POST may already be saved by the phone. Never automatically submit it twice.
            tasks[stage] = {"submission_started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat()}
            save_json(directory / "run.json", state)
            queued = self.request("/queue", {"shell": shell, "command": command, "timeout_seconds": timeout})
            tasks[stage]["id"] = queued["id"]
            save_json(directory / "run.json", state)
        task_id = tasks[stage].get("id")
        if not task_id:
            raise RuntimeError(f"{stage}: queue acknowledgement was lost. Check the App debug queue before retrying; no duplicate was sent.")
        start = time.monotonic()
        deadline = start + timeout + 60
        while time.monotonic() < deadline:
            try:
                result = self.request("/result/" + task_id)
                elapsed = time.monotonic() - start
                tasks[stage]["host_seconds"] = elapsed
                tasks[stage]["resumed_poll"] = "polled_before" in tasks[stage]
                save_json(path, result)
                save_json(directory / "run.json", state)
                return result, elapsed
            except urllib.error.HTTPError as error:
                if error.code != 404:
                    raise
            except (OSError, urllib.error.URLError):
                pass
            time.sleep(1)
        tasks[stage]["polled_before"] = True
        save_json(directory / "run.json", state)
        raise TimeoutError(f"{stage}: no result yet; use --resume {directory}")


def deployment_command(binary, directory):
    data = binary.read_bytes()
    if data[:2] != b"MZ" or len(data) < 64:
        raise ValueError("Benchmark is not a PE executable")
    offset = int.from_bytes(data[0x3c:0x40], "little")
    if data[offset:offset + 4] != b"PE\0\0" or int.from_bytes(data[offset + 4:offset + 6], "little") != 0xaa64:
        raise ValueError("Guest deployment requires an ARM64 benchmark, not the x64 validation build")
    digest = hashlib.sha256(data).hexdigest()
    payload = base64.b64encode(data).decode("ascii")
    command = (
        "$ErrorActionPreference='Stop'\n"
        f"$d='{directory}'\n"
        "New-Item -ItemType Directory -Force -Path $d | Out-Null\n"
        "$p=Join-Path $d 'winanvm-bench-arm64.exe'\n"
        f"[IO.File]::WriteAllBytes($p,[Convert]::FromBase64String('{payload}'))\n"
        f"if((Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash -ne '{digest}'){{throw 'Benchmark hash mismatch'}}\n"
        "& $p --self-test\nexit $LASTEXITCODE\n"
    )
    if len(command.encode("utf-8")) > 900_000:
        raise ValueError("Benchmark exceeds the agent command limit")
    return command, digest


def write_reports(directory, state):
    summary = state.get("summary", [])
    columns = ("case", "status", "rounds", "median", "minimum", "maximum", "unit",
               "higher_is_better", "guest_seconds", "host_task_roundtrip_seconds", "error")
    with (directory / "summary.csv").open("w", encoding="utf-8-sig", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=columns)
        writer.writeheader()
        writer.writerows(summary)
    lines = [
        "# Windows ARM64 基准结果", "",
        "每项保存原始结果；数值不等同于 CPU-Z 分数。时钟来自客体 QPC。",
        "host_task_roundtrip_seconds 包括排队、进程准备和传输；恢复轮询后仅代表剩余等待，不能当作内核耗时。",
        "文件缓存读是热缓存测试，direct_read 绕过 Windows 文件缓存；后者仍可能命中 Android 宿主页缓存。",
        "线程吞吐包含创建与回收线程。设置计时止于窗口响应，不代表页面内容完成绘制。", "",
        "| 项目 | 中位数 | 单位 | 最小到最大 | 状态 |",
        "| --- | ---: | --- | --- | --- |",
    ]
    for row in summary:
        if row["status"] == "ok":
            lines.append(f'| {row["case"]} | {row["median"]:.3f} | {row["unit"]} | '
                         f'{row["minimum"]:.3f}–{row["maximum"]:.3f} | ok |')
        else:
            lines.append(f'| {row["case"]} | | | | failed |')
    by_case = {row["case"]: row for row in summary if row["status"] == "ok"}
    if "cpu_threads_1" in by_case:
        single = by_case["cpu_threads_1"]["median"]
        lines.extend(("", "相对单线程吞吐："))
        for count in (2, 4):
            row = by_case.get(f"cpu_threads_{count}")
            if row:
                lines.append(f'- {count} 线程：{row["median"] / single:.3f} 倍。')
    lines.extend(("", "这些微基准能缩小范围；确认重复翻译、helper 或 TLBI 阻塞仍需同时间窗口的宿主采样。"))
    (directory / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", required=True, help="Phone debug bridge, e.g. http://PHONE_IP:8769")
    parser.add_argument("--token-file", type=Path)
    parser.add_argument("--binary", type=Path, default=ROOT / "build/android/guest-bench/winanvm-bench-arm64.exe")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--resume", type=Path, help="Resume polling an existing run; never requeue completed cases")
    parser.add_argument("--cases", nargs="+", choices=CASES, default=list(CASES))
    parser.add_argument("--settings", action="store_true", help="Also reopen Settings in the current user session")
    parser.add_argument("--rounds", type=int, choices=range(1, 10), metavar="1..9", default=3)
    parser.add_argument("--target-ms", type=int, choices=range(5, 1001), metavar="5..1000", default=150)
    parser.add_argument("--quick", action="store_true", help="One round, 25 ms calibration target")
    args = parser.parse_args()
    try:
        token = args.token_file.read_text(encoding="utf-8-sig").strip() if args.token_file else os.environ.get("WINANVM_DEBUG_TOKEN")
    except OSError as error:
        parser.error(str(error))
    if not token:
        parser.error("Use --token-file or set WINANVM_DEBUG_TOKEN")
    directory = args.resume or args.output or (
        ROOT / "build/android/guest-bench" / (datetime.datetime.now().strftime("run-%Y%m%d-%H%M%S-") + uuid.uuid4().hex[:6]))
    directory = directory.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    try:
        if args.resume:
            state = json.loads((directory / "run.json").read_text(encoding="utf-8"))
        else:
            if (directory / "run.json").exists():
                raise ValueError("Output directory already has a run; use --resume")
            state = {
                "schema": 1, "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
                "guest_directory": r"C:\ProgramData\WinanVMBench\run-" + uuid.uuid4().hex[:12],
                "rounds": 1 if args.quick else args.rounds,
                "target_ms": 25 if args.quick else args.target_ms,
                "cases": list(dict.fromkeys(args.cases + (["settings_launch"] if args.settings else []))),
                "summary": [],
            }
            save_json(directory / "run.json", state)
        bridge = Bridge(args.url, token)
        # The service does not poll while a task runs; old heartbeat is informational, not a veto.
        print("Agent status:", json.dumps(bridge.request("/status")), flush=True)
        print("Reports:", directory, flush=True)
        command, digest = deployment_command(args.binary, state["guest_directory"])
        if state.get("binary_sha256", digest) != digest:
            raise ValueError("Binary changed since this run; keep the original binary when resuming")
        state["binary_sha256"] = digest
        result, _ = bridge.task(state, "deploy", "powershell", command, 120, directory)
        if result.get("exit_code") != 0 or result.get("timed_out"):
            raise RuntimeError("Native benchmark deployment/self-test failed; see deploy-result.json")
        if not any(row.get("type") == "self_test" and row.get("valid") is True
                   for row in (json.loads(line) for line in result.get("stdout", "").splitlines() if line.startswith("{"))):
            raise RuntimeError("Native self-test confirmation is missing")
        state["summary"] = []
        for index, case in enumerate(state["cases"], 1):
            print(f'[{index}/{len(state["cases"])}] {case}', flush=True)
            executable = state["guest_directory"] + r"\winanvm-bench-arm64.exe"
            command = (f'"{executable}" --case {case} --rounds {state["rounds"]} '
                       f'--target-ms {state["target_ms"]} --work-dir "{state["guest_directory"]}"')
            shell = "cmd"
            if case == "settings_launch":
                command = (f"& '{executable}' --case settings_launch --work-dir '{state['guest_directory']}'\n"
                           "exit $LASTEXITCODE")
                shell = "interactive"
            result, elapsed = bridge.task(state, case, shell, command, 120, directory)
            try:
                if result.get("exit_code") != 0 or result.get("timed_out"):
                    raise ValueError(f"exit={result.get('exit_code')} timeout={result.get('timed_out')}")
                rows, samples = parse_samples(result.get("stdout", ""), case)
                expected_rounds = 1 if case == "settings_launch" else state["rounds"]
                if len(samples) != expected_rounds:
                    raise ValueError("Incomplete sample rounds")
                save_json(directory / f"{case}-samples.json", rows)
                row = summarize(case, samples, elapsed)
                print(f'  {row["median"]:.3f} {row["unit"]}', flush=True)
            except (ValueError, KeyError) as error:
                row = {"case": case, "status": "failed", "error": str(error)}
                print("  FAILED:", error, flush=True)
            state["summary"].append(row)
            save_json(directory / "run.json", state)
            write_reports(directory, state)
        print("Finished:", directory / "report.md", flush=True)
        return int(any(row["status"] != "ok" for row in state["summary"]))
    except (OSError, ValueError, RuntimeError, TimeoutError, urllib.error.URLError) as error:
        print(f"Benchmark: {error}\nResume: {directory}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
