#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the fork's GPU-independent acceptance with bounded child lifetimes."""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time


UNIT_TESTS = [
    "test-vfio-migration-shmem",
    "test-multifd-device-state",
    "test-multifd-iov",
    "test-vfio-multifd-recv",
    "test-vfio-migration-shmem-integration",
    "test-qemu-file",
    "test-vmstate",
]
SMOKE_PROFILES = [
    ("single", ["--channels", "1"]),
    ("multifd", ["--channels", "4"]),
    ("tls", ["--channels", "4", "--tls"]),
    ("zlib", ["--channels", "4", "--compression", "zlib"]),
    ("tls-zstd", ["--channels", "4", "--tls",
                  "--compression", "zstd"]),
]
SMOKE_RESULTS = {"normal": "completed",
                 "paused-peer-cancel": "cancelled",
                 "retry-after-cancel": "completed",
                 "peer-disconnect": "failed-as-expected",
                 "retry-after-disconnect": "completed"}
FINAL_DRAIN_RESULTS = {"final-ram-drain-entered": "blocked",
                       "final-ram-drain-cancel": "cancelled",
                       "retry-after-final-drain-cancel": "completed"}
QTEST_CASES = [
    "tcp/uri/plain/none",
    "tcp/channels/plain/none",
    "tcp/plain/cancel",
    "tcp/plain/zlib",
    "tcp/plain/zstd",
    "tcp/tls/psk/match",
    "tcp/tls/psk/mismatch",
]


def run_step(name, command, root, output, report, timeout, env=None,
             require_tests=False, smoke_results=None):
    log = output / (name + ".log")
    record = {"name": name, "command": [str(arg) for arg in command],
              "log": log.name, "status": "running"}
    report["steps"].append(record)
    start = time.monotonic()
    process = None
    try:
        with log.open("w") as stream:
            process = subprocess.Popen(
                command, cwd=root, env=env, stdout=stream,
                stderr=subprocess.STDOUT, start_new_session=True)
            try:
                code = process.wait(timeout=timeout)
            except (subprocess.TimeoutExpired, KeyboardInterrupt):
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.wait()
                record["status"] = "timeout-or-interrupted"
                raise
        record["returncode"] = code
        if code:
            raise RuntimeError(name + " failed; see " + str(log))
        contents = log.read_text()
        if require_tests:
            results = re.findall(r"^(not ok|ok)\s+\d+\b(.*)$", contents,
                                 re.MULTILINE)
            passed = sum(status == "ok" and
                         not re.search(r"#\s*(SKIP|TODO)\b", detail, re.I)
                         for status, detail in results)
            skipped = len(results) - passed
            record.update(tests_passed=passed, tests_skipped=skipped)
            if not passed or any(status != "ok" for status, _ in results):
                raise RuntimeError(name + " did not pass any active tests; "
                                   "see " + str(log))
        if smoke_results is not None:
            cases = [json.loads(line) for line in contents.splitlines()
                     if line.startswith('{"case":')]
            outcomes = {case["case"]: case["result"] for case in cases}
            if (len(cases) != len(smoke_results) or
                    outcomes != smoke_results):
                raise RuntimeError(name + " did not report all smoke outcomes; "
                                   "see " + str(log))
            record["cases"] = cases
        record["status"] = "passed"
    except BaseException:
        # A failed harness can exit while its QEMU children remain alive.
        if process is not None:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
        if record["status"] == "running":
            record["status"] = "failed"
        raise
    finally:
        record["seconds"] = round(time.monotonic() - start, 3)
        print(name + ": " + record["status"], flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--qtest", action="store_true",
                        help="run existing migration qtests; needs AF_UNIX")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    build = args.build_dir.resolve()
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    report = {"status": "running", "steps": [],
              "scope": "userspace VFIO simulation and TCG transport"}
    targets = ["qemu-system-x86_64", "qemu-img"]
    targets += ["tests/unit/" + name for name in UNIT_TESTS]
    if args.qtest:
        targets.append("tests/qtest/migration-test")
    try:
        if not args.skip_build:
            run_step("build", ["ninja", "-C", str(build)] + targets,
                     root, output, report, 1200)
        run_step("report-parser", [sys.executable,
                                  "tests/unit/test-vfio-shmem-report.py"],
                 root, output, report, 30)
        for name in UNIT_TESTS:
            env = None
            if name == "test-vfio-migration-shmem-integration":
                env = dict(os.environ, QEMU_VFIO_TEST_TRACE=str(
                    output / "integration-trace.log"))
            run_step(name, [str(build / "tests/unit" / name), "--tap"],
                     root, output, report, 90, env, require_tests=True)
        for output_format in ("json", "csv"):
            run_step("trace-report-" + output_format,
                     [sys.executable, "scripts/vfio-shmem-report.py",
                      str(output / "integration-trace.log"),
                      "--format", output_format, "--require-complete",
                      "--output", str(output / ("vfio-shmem-summary." +
                                                output_format))],
                     root, output, report, 30)
        for name, options in SMOKE_PROFILES:
            run_step("smoke-" + name,
                     [sys.executable, "tests/migration-shmem-smoke.py",
                      "--qemu", str(build / "qemu-system-x86_64"),
                      "--work-dir", str(output / ("smoke-" + name))] + options,
                     root, output, report, 180, smoke_results=SMOKE_RESULTS)
        final_profiles = [("main", ["--channels", "0"]),
                          ("auto-converge", ["--channels", "4",
                                             "--auto-converge"])]
        for name, options in final_profiles + SMOKE_PROFILES:
            name = "final-drain-" + name
            run_step(name,
                     [sys.executable, "tests/migration-shmem-smoke.py",
                      "--qemu", str(build / "qemu-system-x86_64"),
                      "--work-dir", str(output / name),
                      "--final-drain-only"] + options,
                     root, output, report, 90,
                     smoke_results=FINAL_DRAIN_RESULTS)
        if args.qtest:
            env = dict(os.environ,
                       QTEST_QEMU_BINARY=str(build / "qemu-system-x86_64"),
                       QTEST_QEMU_IMG=str(build / "qemu-img"))
            for index, case in enumerate(QTEST_CASES):
                run_step("qtest-" + str(index),
                         [str(build / "tests/qtest/migration-test"), "--full",
                          "--tap", "-p",
                          "/x86_64/migration/multifd/" + case],
                         root, output, report, 180, env, require_tests=True)
        report["status"] = "passed"
        return 0
    except (OSError, RuntimeError, ValueError, KeyError,
            subprocess.TimeoutExpired) as error:
        report["status"] = "failed"
        report["error"] = str(error)
        print(error, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        report["status"] = "interrupted"
        return 130
    finally:
        result_path = output / "results.json"
        result_path.write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    sys.exit(main())
