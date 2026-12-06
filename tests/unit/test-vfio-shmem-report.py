#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check trace grouping, counter precision and incomplete/error reporting."""
import csv
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[2] / "scripts/vfio-shmem-report.py"
SPEC = importlib.util.spec_from_file_location("vfio_shmem_report", SCRIPT)
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)


def trace(kind, fields, source=1, generation=7):
    return (f"vfio_migration_shmem_{kind}  (0000:41:00.1) "
            f"source={source} generation={generation} {fields}\n")


def complete_trace(source=1):
    records = [
        ("session", "multi=1 ring_size=33554432 max_transfer=1048576 "
                    "max_leases=64"),
        ("summary", "shared_bytes=9007199254740993 compat_bytes=4096 "
                    "copied_bytes=8192"),
        ("leases", "acquired=4 completed=2 peak=4 abandoned=1 failed=1"),
        ("driver", "acquire_errors=0 finish_errors=1 eagain=3 lease_limit=2 "
                   "precopy_empty=1"),
        ("poll", "calls=4 timeouts=1 errors=0 interrupts=1 cancelled=2 "
                 "wait_ns=2500000"),
    ]
    records += [("wait", "reason=" + reason + " calls=2 wait_ns=1250000")
                for reason in REPORT.WAIT_REASONS]
    return [trace(kind, fields, source) for kind, fields in records]


class ReportTest(unittest.TestCase):
    def test_interleaved_directions(self):
        lines = []
        for source, target in zip(complete_trace(1), complete_trace(0)):
            lines += [source, "unrelated log line\n", target]
        records = REPORT.parse_log(lines, "combined-directions.log")
        self.assertEqual(len(records), 2)
        self.assertEqual({r["direction"] for r in records},
                         {"source", "target"})
        self.assertTrue(all(r["complete_statistics"] for r in records))
        stream = io.StringIO()
        REPORT.write_report(records, stream, "json")
        parsed = json.loads(stream.getvalue())
        self.assertEqual(parsed["sessions"][0]["summary"]["shared_bytes"],
                         9007199254740993)

    def test_csv_units_and_failed_copy(self):
        records = REPORT.parse_log(complete_trace(), "source.log")
        stream = io.StringIO()
        REPORT.write_report(records, stream, "csv")
        row = next(csv.DictReader(io.StringIO(stream.getvalue())))
        self.assertEqual(row["poll_thread_wait_ms"], "2.5")
        self.assertEqual(row["recv-order_thread_wait_ms"], "1.25")
        self.assertEqual(row["compat_bytes"], "4096")
        self.assertEqual(row["copied_bytes"], "8192")

    def test_partial_statistics(self):
        records = REPORT.parse_log(complete_trace()[:2], "killed.log")
        self.assertFalse(records[0]["complete_statistics"])
        self.assertIn("leases", records[0]["missing"])
        self.assertIn("wait:recv-order", records[0]["missing"])

    def test_duplicate_records(self):
        with self.assertRaisesRegex(ValueError, "duplicate record"):
            REPORT.parse_log(complete_trace() + complete_trace(),
                             "appended.log")

    def test_invalid_fields(self):
        cases = [
            trace("summary", "shared_bytes=-1 compat_bytes=0 copied_bytes=0"),
            trace("summary", "shared_bytes=1 compat_bytes=0 copied_bytes=0 "
                             "shared_bytes=2"),
            trace("summary", "shared_bytes=18446744073709551616 "
                             "compat_bytes=0 copied_bytes=0"),
            trace("wait", "reason=unknown calls=0 wait_ns=0"),
            trace("summary", "shared_bytes=1 compat_bytes=0"),
        ]
        for line in cases:
            with self.subTest(line=line), self.assertRaises(ValueError):
                REPORT.parse_log([line], "bad.log")

    def test_cli_complete_and_incomplete(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "trace.log"
            log.write_text("".join(complete_trace()))
            command = [sys.executable, str(SCRIPT),
                       "--require-complete", str(log)]
            result = subprocess.run(command, capture_output=True, text=True,
                                    timeout=10, check=True)
            self.assertTrue(json.loads(result.stdout)["sessions"][0]
                            ["complete_statistics"])
            log.write_text(complete_trace()[0])
            result = subprocess.run(command, capture_output=True, text=True,
                                    timeout=10, check=False)
            self.assertEqual(result.returncode, 2)
            self.assertIn("incomplete session statistics", result.stderr)

    def test_same_generation_separate_logs(self):
        records = REPORT.parse_log(complete_trace(), "vm1.log")
        records += REPORT.parse_log(complete_trace(), "vm2.log")
        self.assertEqual([r["log"] for r in records], ["vm1.log", "vm2.log"])


if __name__ == "__main__":
    unittest.main()
