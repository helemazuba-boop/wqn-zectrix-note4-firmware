#!/usr/bin/env python3
"""Send an untrusted candidate to the physically confirmed recovery staging screen."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from capture_recovery_evidence import open_port
from recovery_candidate_bundle import bundle, pin
from storage_evidence_receive import read_bound, verify_bundle


OFFER = re.compile(rb"WQCS1 O ([0-9a-f]{32}) ([0-9a-f]{32}) ([0-9a-f]{12}) ([0-9a-f]{64}) ([0-9a-f]{64})")
BLOCK_BYTES = 192


def verify_export(folder, manifest):
    expected = pin(manifest, 32).hex()
    verify_bundle(folder, expected)
    raw = read_bound(folder / "manifest.json", 1024 * 1024)
    if hashlib.sha256(raw).hexdigest() != expected:
        raise ValueError("logical export manifest changed")
    data = json.loads(raw)
    if not data["capture_complete"]:
        raise ValueError("complete logical export required")
    identity = data["identity"]
    return tuple(identity[key].encode("ascii") for key in (
        "capture_id", "mac", "firmware_elf_sha256")) + (expected.encode("ascii"),)


def wait(io, pattern, deadline, challenge=None):
    while time.monotonic() < deadline:
        raw = io.read_line(min(0.25, max(0, deadline - time.monotonic())))
        if raw is None:
            continue
        if not raw:
            raise OSError("candidate serial channel closed")
        if not raw.endswith(b"\n"):
            raise ValueError("unterminated serial frame")
        message = raw.removesuffix(b"\n").removesuffix(b"\r")
        if challenge and message.startswith(b"WQCS1 F " + challenge + b" "):
            error = message.split()[-1].decode("ascii", "replace")
            raise ValueError(f"device refused candidate staging ({error})")
        match = pattern.fullmatch(message)
        if match:
            return match
    raise TimeoutError("device did not confirm the candidate transfer")


def exchange(io, expected, candidate, manifest, domain, timeout):
    deadline = time.monotonic() + timeout
    challenge, *actual = wait(io, OFFER, deadline).groups()
    if tuple(actual) != expected:
        raise ValueError("device offer differs from the verified logical export")
    with tempfile.TemporaryDirectory(prefix="wqn-candidate-send-") as directory:
        wire = Path(directory) / "candidate.wqc"
        bundle(candidate, manifest, challenge.decode(), actual[1].decode(), actual[2].decode(), domain, wire)
        size = wire.stat().st_size
        token = b"W" if domain == "word" else b"N"
        io.write(b"WQCS1 P " + challenge + b" " + token + f" {size:08x} {manifest}\n".encode())
        ack = re.compile(rb"WQCS1 A " + challenge + rb" ([0-9a-f]{8})")

        def expect_offset(expected_offset):
            if int(wait(io, ack, deadline, challenge)[1], 16) != expected_offset:
                raise ValueError("device acknowledged an unexpected byte offset")

        digest = hashlib.sha256()
        offset = 0
        expect_offset(offset)
        with wire.open("rb") as stream:
            while chunk := stream.read(BLOCK_BYTES):
                io.write(f"WQCS1 D {offset:08x} ".encode() + chunk.hex().encode() + b"\n")
                offset += len(chunk)
                digest.update(chunk)
                expect_offset(offset)
        if offset != size:
            raise ValueError("local candidate changed during transfer")
        io.write(b"WQCS1 E " + challenge + b"\n")
        success = re.compile(rb"WQCS1 S " + challenge + rb" ([0-9a-f]{64})")
        if wait(io, success, deadline, challenge)[1].decode() != digest.hexdigest():
            raise ValueError("device readback digest differs from transmitted candidate")
    return {"status": "candidate_staged", "wire_bytes": size, "wire_sha256": digest.hexdigest(),
            "installation_ready": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--windows-port", required=True)
    parser.add_argument("--export", required=True, type=Path)
    parser.add_argument("--export-manifest-sha256", required=True)
    parser.add_argument("--candidate", required=True, type=Path)
    parser.add_argument("--candidate-manifest-sha256", required=True)
    parser.add_argument("--domain", choices=("word", "note"), required=True)
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 1800:
        parser.error("timeout outside bounds")
    expected = verify_export(args.export, args.export_manifest_sha256)
    manifest = pin(args.candidate_manifest_sha256, 32).hex()
    io = open_port(args.windows_port)
    try:
        result = exchange(io, expected, args.candidate, manifest, args.domain, args.timeout)
    finally:
        io.close()
    print(json.dumps(result))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        print(json.dumps({"status": "candidate_staging_unconfirmed", "error": str(error)}), file=sys.stderr)
        raise SystemExit(1)
