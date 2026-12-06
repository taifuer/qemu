#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""TCG/TCP regression for the shared-buffer patch's common multifd changes.

This test exercises real QEMU migration, not VFIO or GPU DMA. It needs no disk
image, guest OS, KVM or Unix-domain listener. A tiny x86 BIOS updates a RAM
counter while a deterministic 16 MiB region migrates over two TCP channels.
It also cancels with the destination stopped and injects a peer disconnect,
then retries each migration from the same source. Optional TLS and compression
exercise the public transport combinations. A final-RAM-drain case stops the
peer after switchover preparation and cancels only after the RAM completion
trace proves that the source has entered the final transfer. Run with
--qemu /path/to/qemu; --final-drain-only selects this regression alone.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import re
import select
import signal
import socket
import struct
import subprocess
import tempfile
import time


RAM_SIZE = 64 << 20
PAYLOAD_OFFSET = 2 << 20
PAYLOAD_SIZE = 16 << 20
FINAL_PAYLOAD_SIZE = 48 << 20
COUNTER_OFFSET = 0x7000


class VM:
    def __init__(self, binary, directory, name, bios, payload=None,
                 incoming=False, channels=2, compression="none", tls_dir=None,
                 trace=False):
        self.parameters = {"channels": channels, "compression": compression,
                           "tls": tls_dir is not None}
        self.memory = directory / (name + ".ram")
        with self.memory.open("wb") as stream:
            stream.truncate(RAM_SIZE)
            if payload is not None:
                stream.seek(PAYLOAD_OFFSET)
                stream.write(payload)
        self.stderr_path = directory / (name + ".stderr")
        self.stderr = self.stderr_path.open("wb")
        args = [
            str(binary), "-machine", "q35,accel=tcg,memory-backend=ram",
            "-m", "64M", "-smp", "1", "-nodefaults", "-display", "none",
            "-monitor", "none", "-serial", "none", "-qmp", "stdio",
            "-object",
            "memory-backend-file,id=ram,size=64M,share=on,mem-path=" +
            str(self.memory),
            "-bios", str(bios),
        ]
        self.trace_path = directory / (name + ".trace")
        if trace:
            events = directory / (name + ".events")
            events.write_text("ram_save_complete\n"
                              "multifd_send_sync_main_wait\n"
                              "migration_completion_vm_stop\n"
                              "migration_cancel\n"
                              "migrate_set_state\n")
            args += ["-trace", "events=" + str(events) +
                     ",file=" + str(self.trace_path)]
        args += ["-incoming", "defer"] if incoming else ["-S"]
        self.process = subprocess.Popen(
            args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=self.stderr, bufsize=0)
        self.buffer = bytearray()
        self.sequence = 0
        self.paused = False
        try:
            assert "QMP" in self.read_message(time.monotonic() + 15)
            self.qmp("qmp_capabilities")
            self.qmp("migrate-set-capabilities", {
                "capabilities": [
                    {"capability": "multifd", "state": bool(channels)},
                ]})
            parameters = {"max-bandwidth": 256 << 20}
            if channels:
                parameters.update({"multifd-channels": channels,
                                   "multifd-compression": compression})
            if tls_dir is not None:
                credentials = {"qom-type": "tls-creds-psk", "id": "tls0",
                               "endpoint": "server" if incoming else "client",
                               "dir": str(tls_dir)}
                if not incoming:
                    credentials["username"] = "qemu"
                self.qmp("object-add", credentials)
                parameters["tls-creds"] = "tls0"
            self.qmp("migrate-set-parameters", parameters)
        except Exception:
            self.close()
            raise

    def read_message(self, deadline):
        while True:
            end = self.buffer.find(b"\n")
            if end >= 0:
                line = bytes(self.buffer[:end])
                del self.buffer[:end + 1]
                if line.strip():
                    return json.loads(line)
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("QMP response timeout")
            ready, _, _ = select.select([self.process.stdout], [], [],
                                        remaining)
            if not ready:
                raise TimeoutError("QMP response timeout")
            data = os.read(self.process.stdout.fileno(), 65536)
            if not data:
                raise RuntimeError("QEMU exited: " +
                                   self.stderr_path.read_text(errors="replace"))
            self.buffer.extend(data)

    def qmp_send(self, command, arguments=None):
        self.sequence += 1
        request = {"execute": command, "id": self.sequence}
        if arguments is not None:
            request["arguments"] = arguments
        self.process.stdin.write((json.dumps(request) + "\n").encode())
        return self.sequence

    def qmp(self, command, arguments=None, timeout=15):
        sequence = self.qmp_send(command, arguments)
        deadline = time.monotonic() + timeout
        while True:
            reply = self.read_message(deadline)
            if reply.get("id") != sequence:
                continue
            if "error" in reply:
                raise RuntimeError(command + ": " + json.dumps(reply["error"]))
            return reply["return"]

    def counter(self):
        with self.memory.open("rb") as stream:
            stream.seek(COUNTER_OFFSET)
            return struct.unpack("<I", stream.read(4))[0]

    def verify_running(self):
        assert self.qmp("query-status")["status"] == "running"
        previous = self.counter()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            value = self.counter()
            if value != previous:
                return [previous, value]
            time.sleep(0.02)
        raise AssertionError("Guest RAM counter stopped")

    def close(self):
        if self.process.poll() is None:
            if self.paused:
                self.process.send_signal(signal.SIGCONT)
                self.paused = False
            try:
                self.qmp("quit", timeout=3)
                self.process.wait(timeout=3)
            except (OSError, RuntimeError, TimeoutError,
                    subprocess.TimeoutExpired):
                self.process.kill()
                self.process.wait(timeout=3)
        self.process.stdin.close()
        self.process.stdout.close()
        self.stderr.close()

    def __enter__(self):
        return self

    def __exit__(self, *unused):
        self.close()


def wait_status(vm, wanted, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        status = vm.qmp("query-migrate",
                        timeout=max(0.01, deadline - time.monotonic()))
        if status.get("status") in wanted:
            return status
        if status.get("status") in {"failed", "cancelled", "completed"}:
            raise AssertionError("Unexpected migration state: " + str(status))
        time.sleep(0.02)
    raise TimeoutError("Migration state did not reach " + str(wanted))


def listen(destination):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    uri = "tcp:127.0.0.1:" + str(port)
    destination.qmp("migrate-incoming", {"uri": uri})
    return uri


def verify_payload(destination, expected):
    with destination.memory.open("rb") as stream:
        stream.seek(PAYLOAD_OFFSET)
        restored = stream.read(len(expected))
    assert restored == expected
    return hashlib.sha256(restored).hexdigest()


def report(source, case, result, **details):
    print(json.dumps({"case": case, "result": result,
                      **source.parameters, **details}), flush=True)


def complete(source, destination, payload, case):
    uri = listen(destination)
    source.qmp("migrate", {"uri": uri})
    status = wait_status(source, {"completed"})
    deadline = time.monotonic() + 10
    while destination.qmp("query-status")["status"] != "running":
        if time.monotonic() >= deadline:
            raise TimeoutError("Destination did not resume")
        time.sleep(0.02)
    counters = destination.verify_running()
    digest = verify_payload(destination, payload)
    report(source, case, "completed", sha256=digest,
           payload_bytes=len(payload), counter=counters,
           total_time_ms=status.get("total-time"),
           downtime_ms=status.get("downtime"))


def final_drain(source, destination, timeout=10):
    """Cancel with the peer frozen and a trace-confirmed final RAM transfer."""
    source.qmp("migrate-set-capabilities", {"capabilities": [
        {"capability": "pause-before-switchover", "state": True}]})
    # Rate-limit the first iteration, then allow a large switchover estimate.
    # This leaves bulk RAM pending, instead of relying on a dirtying race.
    source.qmp("migrate-set-parameters", {
        "max-bandwidth": 64 << 10,
        "avail-switchover-bandwidth": 1 << 30,
        "downtime-limit": 1000})
    source.qmp("migrate", {"uri": listen(destination)})
    status = wait_status(source, {"pre-switchover"})
    remaining = status["ram"]["remaining"]
    assert remaining >= 32 << 20, status
    assert source.qmp("query-status")["status"] == "finish-migrate"
    destination.process.send_signal(signal.SIGSTOP)
    destination.paused = True
    deadline = time.monotonic() + 5
    while True:
        pid, stopped = os.waitpid(destination.process.pid,
                                  os.WUNTRACED | os.WNOHANG)
        if pid:
            assert os.WIFSTOPPED(stopped)
            break
        if time.monotonic() >= deadline:
            raise TimeoutError("Destination did not stop")
        time.sleep(0.01)
    # A broken BQL path can also delay this reply; the RAM trace, rather than
    # the reply, proves that migrate-continue advanced the migration.
    source.qmp_send("migrate-continue", {"state": "pre-switchover"})

    deadline = time.monotonic() + 5
    while True:
        trace = source.trace_path.read_text()
        entry = re.search(r"ram_save_complete dirty=(\d+), done=0", trace)
        if entry:
            break
        if time.monotonic() >= deadline:
            raise TimeoutError("Source did not enter final RAM drain")
        time.sleep(0.02)
    dirty_pages = int(entry.group(1))
    assert dirty_pages >= (32 << 20) // 4096, dirty_pages
    counter = source.counter()
    # Give TCP buffers time to fill.  The peer remains frozen throughout
    # cancellation and source recovery; resuming it must not rescue the test.
    time.sleep(0.2)
    assert source.counter() == counter
    trace = source.trace_path.read_text()
    assert "done=1" not in trace[entry.end():], trace
    details = {"remaining_before_continue": remaining,
               "final_dirty_pages": dirty_pages,
               "source_counter_at_drain": counter,
               "peer_stopped": True, "trace": str(source.trace_path),
               "sync_wait_after_final_entry":
                   "multifd_send_sync_main_wait" in trace[entry.end():]}
    report(source, "final-ram-drain-entered", "blocked", **details)
    started = time.monotonic()
    response_ms = None
    phase = "qmp-response"
    try:
        source.qmp("migrate_cancel", timeout=timeout)
        response_ms = round((time.monotonic() - started) * 1000, 1)
        phase = "cancelled-state"
        wait_status(source, {"cancelled"}, timeout=timeout)
        phase = "source-resume"
        counters = source.verify_running()
    except TimeoutError:
        # Keep the pre-cleanup trace: closing the frozen peer can unblock the
        # source and cause the previously queued QMP command to run later.
        snapshot = source.trace_path.with_suffix(".timeout.trace")
        snapshot.write_text(source.trace_path.read_text())
        report(source, "final-ram-drain-cancel", "timeout",
               phase=phase, qmp_response_ms=response_ms,
               timeout_trace=str(snapshot),
               cancel_ms=round((time.monotonic() - started) * 1000, 1),
               **details)
        raise
    report(source, "final-ram-drain-cancel", "cancelled",
           qmp_response_ms=response_ms,
           cancel_ms=round((time.monotonic() - started) * 1000, 1),
           source_counter=counters, **details)
    source.qmp("migrate-set-capabilities", {"capabilities": [
        {"capability": "pause-before-switchover", "state": False}]})
    source.qmp("migrate-set-parameters", {
        "max-bandwidth": 256 << 20,
        "avail-switchover-bandwidth": 0,
        "downtime-limit": 300})


def run(binary, directory, channels=2, compression="none", tls=False,
        final_drain_only=False, auto_converge=False):
    directory.mkdir(parents=True, exist_ok=True)
    bios = bytearray(b"\xff" * 65536)
    # cli; DS=SS=0; SP=0x8000; loop: inc dword [0x7000]; jmp loop
    code = bytes.fromhex("fa 31 c0 8e d8 8e d0 bc 00 80 66 ff 06 00 70 eb f9")
    bios[:len(code)] = code
    bios[0xfff0:0xfff5] = bytes.fromhex("ea 00 00 00 f0")
    bios_path = directory / "counter-bios.bin"
    bios_path.write_bytes(bios)
    payload = random.Random(0x5646494f).randbytes(PAYLOAD_SIZE)
    tls_dir = None
    if tls:
        tls_dir = directory / "tls"
        tls_dir.mkdir(mode=0o700, exist_ok=True)
        psk = tls_dir / "keys.psk"
        psk.write_text("qemu:" + os.urandom(32).hex() + "\n")
        psk.chmod(0o600)

    def vm(name, data=None, incoming=False, trace=False):
        return VM(binary, directory, name, bios_path, data,
                  incoming=incoming, channels=channels,
                  compression=compression, tls_dir=tls_dir, trace=trace)

    if final_drain_only:
        final_payload = random.Random(0x44524149).randbytes(FINAL_PAYLOAD_SIZE)
        with vm("final-source", final_payload, trace=True) as source:
            source.parameters["auto_converge"] = auto_converge
            if auto_converge:
                source.qmp("migrate-set-capabilities", {"capabilities": [
                    {"capability": "auto-converge", "state": True}]})
            source.qmp("cont")
            source.verify_running()
            with vm("final-target", incoming=True) as destination:
                final_drain(source, destination)
            with vm("final-retry-target", incoming=True) as destination:
                complete(source, destination, final_payload,
                         "retry-after-final-drain-cancel")
        return

    with vm("normal-source", payload) as source:
        source.qmp("cont")
        source.verify_running()
        with vm("normal-target", incoming=True) as destination:
            complete(source, destination, payload, "normal")

    with vm("retry-source", payload) as source:
        source.qmp("cont")
        source.verify_running()
        # Keep this cancellation exercise before the BQL-held final RAM drain.
        source.qmp("migrate-set-capabilities", {"capabilities": [
            {"capability": "pause-before-switchover", "state": True}]})
        with vm("cancel-target", incoming=True) as destination:
            source.qmp("migrate-set-parameters", {"max-bandwidth": 64 << 10})
            uri = listen(destination)
            source.qmp("migrate", {"uri": uri})
            wait_status(source, {"active"})
            destination.process.send_signal(signal.SIGSTOP)
            destination.paused = True
            source.qmp("migrate-set-parameters", {"max-bandwidth": 256 << 20})
            time.sleep(0.2)
            cancel_state = source.qmp("query-migrate")["status"]
            assert cancel_state in {"active", "pre-switchover"}
            start = time.monotonic()
            source.qmp("migrate_cancel", timeout=10)
            wait_status(source, {"cancelled"}, timeout=10)
            counters = source.verify_running()
            report(source, "paused-peer-cancel", "cancelled",
                   cancel_ms=round((time.monotonic() - start) * 1000, 1),
                   cancel_state=cancel_state, source_counter=counters)
        source.qmp("migrate-set-capabilities", {"capabilities": [
            {"capability": "pause-before-switchover", "state": False}]})
        with vm("retry-target", incoming=True) as destination:
            complete(source, destination, payload, "retry-after-cancel")

    with vm("disconnect-source", payload) as source:
        source.qmp("cont")
        source.verify_running()
        with vm("disconnect-target", incoming=True) as destination:
            source.qmp("migrate-set-parameters", {"max-bandwidth": 64 << 10})
            source.qmp("migrate", {"uri": listen(destination)})
            wait_status(source, {"active"})
            destination.process.kill()
            destination.process.wait(timeout=5)
            status = wait_status(source, {"failed"}, timeout=10)
            report(source, "peer-disconnect", "failed-as-expected",
                   source_counter=source.verify_running(),
                   error=status.get("error-desc"))
        source.qmp("migrate-set-parameters", {"max-bandwidth": 256 << 20})
        with vm("disconnect-retry-target", incoming=True) as destination:
            complete(source, destination, payload, "retry-after-disconnect")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path)
    parser.add_argument("--channels", type=int, choices=range(0, 17),
                        default=2,
                        help="multifd channels; zero selects the main channel")
    parser.add_argument("--compression", choices=("none", "zlib", "zstd"),
                        default="none")
    parser.add_argument("--tls", action="store_true",
                        help="use generated test-only TLS PSK credentials")
    parser.add_argument("--final-drain-only", action="store_true",
                        help="cancel during blocked final RAM drain and retry")
    parser.add_argument("--auto-converge", action="store_true",
                        help="enable auto-converge in the final-drain case")
    args = parser.parse_args()
    if args.auto_converge and not args.final_drain_only:
        parser.error("--auto-converge requires --final-drain-only")
    binary = args.qemu.resolve()
    if args.work_dir:
        run(binary, args.work_dir.resolve(), args.channels,
            args.compression, args.tls, args.final_drain_only,
            args.auto_converge)
    else:
        with tempfile.TemporaryDirectory(prefix="qemu-multifd-smoke-") as path:
            run(binary, Path(path), args.channels, args.compression, args.tls,
                args.final_drain_only, args.auto_converge)


if __name__ == "__main__":
    main()
