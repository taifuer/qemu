#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize shared-migration log traces, keeping each QEMU log separate."""
import argparse
import csv
import json
from pathlib import Path
import re
import sys


FIELDS = {
    "session": {"multi", "ring_size", "max_transfer", "max_leases"},
    "summary": {"shared_bytes", "compat_bytes", "copied_bytes"},
    "leases": {"acquired", "completed", "peak", "abandoned", "failed"},
    "driver": {"acquire_errors", "finish_errors", "eagain", "lease_limit",
               "precopy_empty"},
    "poll": {"calls", "timeouts", "errors", "interrupts", "cancelled",
             "wait_ns"},
    "wait": {"reason", "calls", "wait_ns"},
}
WAIT_REASONS = ("send-window", "send-drain", "recv-ready", "recv-window",
                "recv-order")
EVENT = re.compile(r"\bvfio_migration_shmem_(" + "|".join(FIELDS) + r")\b")
BODY = re.compile(r"^\s+\((.*?)\) source=([01]) generation=([0-9]+) (.*)$")
CSV_FIELDS = ["log", "device", "direction", "generation",
              "complete_statistics", "missing", "shared_bytes", "compat_bytes",
              "copied_bytes", "acquired", "completed", "peak", "abandoned",
              "failed", "acquire_errors", "finish_errors", "eagain",
              "lease_limit", "precopy_empty", "poll_calls", "poll_timeouts",
              "poll_errors", "poll_interrupts", "poll_cancelled",
              "poll_thread_wait_ms"]
for reason in WAIT_REASONS:
    CSV_FIELDS += [reason + "_calls", reason + "_thread_wait_ms"]


def integer(value):
    if not value.isascii() or not value.isdecimal():
        raise ValueError("expected an unsigned decimal counter")
    result = int(value)
    if result > (1 << 64) - 1:
        raise ValueError("counter exceeds uint64")
    return result


def parse_log(lines, label):
    sessions = {}
    for lineno, line in enumerate(lines, 1):
        event = EVENT.search(line)
        if not event:
            continue
        try:
            body = BODY.match(line[event.end():].rstrip("\r\n"))
            if not body:
                raise ValueError("malformed shared-migration trace")
            device, source, generation, text = body.groups()
            key = (device, source, integer(generation))
            record = sessions.setdefault(key, {
                "log": label, "device": device,
                "direction": "source" if source == "1" else "target",
                "generation": key[2], "waits": {},
            })
            kind = event.group(1)
            values = {}
            for token in text.split():
                field, value = token.split("=", 1)
                if field in values:
                    raise ValueError("duplicate field " + field)
                values[field] = value if field == "reason" else integer(value)
            if values.keys() != FIELDS[kind]:
                raise ValueError("unexpected fields for " + kind)
            if kind == "wait":
                reason = values.pop("reason")
                if reason not in WAIT_REASONS:
                    raise ValueError("unknown wait reason " + reason)
                container, section = record["waits"], reason
            else:
                container, section = record, kind
            if section in container:
                raise ValueError("duplicate record; "
                                 "use one log per QEMU process")
            container[section] = values
        except ValueError as error:
            raise ValueError(f"{label}:{lineno}: {error}") from error
    for record in sessions.values():
        missing = [kind for kind in FIELDS if kind != "wait" and
                   kind not in record]
        missing += ["wait:" + reason for reason in WAIT_REASONS
                    if reason not in record["waits"]]
        record["missing"] = missing
        record["complete_statistics"] = not missing
    return list(sessions.values())


def write_report(records, stream, output_format):
    if output_format == "json":
        json.dump({
            "schema_version": 1,
            "wait_time_scope": "sum of thread waits; concurrent waits overlap",
            "completion_scope": "statistics completeness, not VM outcome",
            "sessions": records,
        }, stream, indent=2)
        stream.write("\n")
        return
    writer = csv.DictWriter(stream, fieldnames=CSV_FIELDS)
    writer.writeheader()
    for record in records:
        row = {key: record[key] for key in CSV_FIELDS[:5]}
        row["missing"] = ";".join(record["missing"])
        for kind in ("summary", "leases", "driver"):
            row.update(record.get(kind, {}))
        for field, value in record.get("poll", {}).items():
            if field == "wait_ns":
                row["poll_thread_wait_ms"] = value / 1_000_000
            else:
                row["poll_" + field] = value
        for reason, values in record["waits"].items():
            row[reason + "_calls"] = values["calls"]
            row[reason + "_thread_wait_ms"] = values["wait_ns"] / 1_000_000
        writer.writerow(row)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    parser.add_argument("--format", choices=("json", "csv"), default="json")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--require-complete", action="store_true")
    args = parser.parse_args()
    try:
        records = []
        for path in args.logs:
            with path.open(encoding="utf-8") as stream:
                records += parse_log(stream, str(path))
        if not records:
            raise ValueError("no shared-migration summary events found")
        if args.require_complete and any(
                not record["complete_statistics"] for record in records):
            raise ValueError("incomplete session statistics")
        if args.output:
            with args.output.open("w", encoding="utf-8", newline="") as stream:
                write_report(records, stream, args.format)
        else:
            write_report(records, sys.stdout, args.format)
    except (OSError, UnicodeError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
