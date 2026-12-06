#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check shared migration ABI layout without linking or running binaries."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--header", type=Path,
                        default=root / "hw/vfio/gim-mig-shmem.h")
    parser.add_argument("--peer-header", type=Path)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--cflags", default=os.environ.get("CFLAGS", ""))
    args = parser.parse_args()
    header = args.header.read_bytes()
    if args.peer_header and args.peer_header.read_bytes() != header:
        parser.error("QEMU and driver ABI headers differ byte-for-byte")
    with tempfile.TemporaryDirectory(prefix="vfio-shmem-abi-") as directory:
        work = Path(directory)
        (work / "abi.h").write_bytes(header)
        source = Path(__file__).with_name("vfio-shmem-abi.c")
        for bits in (32, 64):
            command = shlex.split(args.cc) + shlex.split(args.cflags) + [
                "-std=c11", "-Wall", "-Wextra", "-Werror", "-c",
                "-m" + str(bits), "-DABI_BITS=" + str(bits),
                "-I", str(work), str(source), "-o", str(work / "abi.o"),
            ]
            subprocess.run(command, check=True, timeout=30)
    print(json.dumps({"result": "passed", "pointer_bits": [32, 64],
                      "sha256": hashlib.sha256(header).hexdigest(),
                      "peer_compared": args.peer_header is not None}))


if __name__ == "__main__":
    main()
