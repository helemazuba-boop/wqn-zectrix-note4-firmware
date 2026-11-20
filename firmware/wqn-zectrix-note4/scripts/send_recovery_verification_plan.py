#!/usr/bin/env python3
"""Send a plan for device-confirmed, read-only recovery history verification."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import time

from capture_recovery_evidence import open_port
from outbox_forensics import UUID
from storage_evidence_receive import MAX_FILE, pin, read_bound, verify_bundle


WORD_MODES = ("sequential", "random", "dictionary", "review", "intake", "shuffle", "mistakes")
NOTE_MODES = ("sequential", "recent")
WORD_STEMS = ("wsq", "wsr", "wsd", "wsv", "wsi", "wsh", "wsm")
OFFER = re.compile(rb"WQVP1 O ([0-9a-f]{32}) ([0-9a-f]{32}) ([0-9a-f]{12}) ([0-9a-f]{64}) ([0-9a-f]{64})")


def compact_uuid(value):
    if not UUID.fullmatch(value):
        raise ValueError("expected a complete UUID")
    return value.replace("-", "")[:24]


def plan_from_bundle(args):
    for value in (args.user_id, args.device_id, args.session_id):
        compact_uuid(value)
    kind = {"word": "W", "local-word": "L", "note": "N"}[args.kind]
    modes = NOTE_MODES if kind == "N" else WORD_MODES
    if args.mode not in modes or (kind == "L" and args.mode not in ("sequential", "shuffle")):
        raise ValueError("unsupported study mode for this plan")
    mode = modes.index(args.mode)
    shuffle = kind == "L" and args.mode == "shuffle"
    if (kind != "L" and args.descriptor_backup) or (shuffle != bool(args.eligibility_round)) or (
        args.eligibility_backup and not shuffle
    ):
        raise ValueError("invalid descriptor or immutable eligibility selection")
    expected_manifest = pin(args.manifest_sha256, 32).hex()
    verify_bundle(args.bundle, expected_manifest)
    raw = read_bound(args.bundle / "manifest.json", 1024 * 1024)
    if hashlib.sha256(raw).hexdigest() != expected_manifest:
        raise ValueError("logical export manifest changed")
    manifest = json.loads(raw)
    if not manifest["capture_complete"]:
        raise ValueError("complete logical export required")
    identity = manifest["identity"]
    expected_offer = tuple(identity[key].encode("ascii") for key in (
        "capture_id", "mac", "firmware_elf_sha256")) + (expected_manifest.encode("ascii"),)
    files = {bytes.fromhex(row["name_hex"]).decode("utf-8", "surrogateescape"): row
        for row in manifest["entities"] if row["domain"] == 0 and row["presence"] == 1 and row["error"] == 0}

    def file_pin(stem, role, allow_empty=False):
        name = stem + {"P": ".v1", "R": ".rec", "B": ".bak"}[role]
        if name not in files:
            raise ValueError(f"source missing from verified export: {name}")
        row = files[name]
        raw = read_bound(args.bundle / "files" / name, MAX_FILE)
        digest = hashlib.sha256(raw).hexdigest()
        if (len(raw) != row["captured_bytes"] or digest != row["sha256"] or
                (not raw and not allow_empty)):
            raise ValueError(f"source bytes changed or are incomplete: {name}")
        return f"{role}{len(raw):08x}{digest}"

    def role(backup):
        return "B" if backup else "P"

    fields = [kind, str(mode), args.user_id, args.device_id, args.session_id,
        file_pin("nses" if kind == "N" else WORD_STEMS[mode], role(args.session_backup)),
        file_pin("nout" if kind == "N" else "wout", args.journal_role, allow_empty=True),
        file_pin("wl" + compact_uuid(args.session_id), role(args.descriptor_backup)) if kind == "L" else "-",
        file_pin("we" + compact_uuid(args.eligibility_round), role(args.eligibility_backup)) if shuffle else "-"]
    return expected_offer, " ".join(fields).encode("ascii")


def exchange(io, identity, fields, timeout):
    deadline = time.monotonic() + timeout
    expected_ack = None
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        raw = io.read_line(min(remaining, 0.25))
        if raw is None:
            continue
        if not raw:
            raise OSError("recovery serial channel closed")
        if not raw.endswith(b"\n"):
            raise ValueError("unterminated serial frame")
        line = raw.removesuffix(b"\n").removesuffix(b"\r")
        if expected_ack is not None and line == expected_ack:
            return
        offer = OFFER.fullmatch(line)
        if offer and expected_ack is None:
            challenge, *actual = offer.groups()
            if tuple(actual) != identity:
                raise ValueError("device offer differs from the verified logical export")
            io.write(b"WQVP1 P " + challenge + b" " + fields + b"\n")
            expected_ack = b"WQVP1 A " + challenge
    raise TimeoutError("device did not acknowledge the verification plan")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--windows-port", required=True)
    parser.add_argument("--bundle", required=True, type=Path)
    parser.add_argument("--manifest-sha256", required=True)
    parser.add_argument("--kind", required=True, choices=("word", "local-word", "note"))
    parser.add_argument("--mode", required=True, choices=WORD_MODES + ("recent",))
    for name in ("user-id", "device-id", "session-id"):
        parser.add_argument("--" + name, required=True)
    for name in ("session", "descriptor", "eligibility"):
        parser.add_argument(f"--{name}-backup", action="store_true")
    journal = parser.add_mutually_exclusive_group()
    journal.add_argument("--journal-backup", dest="journal_role", action="store_const", const="B",
                         help="select the published .bak journal")
    journal.add_argument("--journal-recovery", dest="journal_role", action="store_const", const="R",
                         help="select the published .rec journal")
    parser.set_defaults(journal_role="P")
    parser.add_argument("--eligibility-round")
    args = parser.parse_args()
    identity, fields = plan_from_bundle(args)
    port = open_port(args.windows_port)
    try:
        exchange(port, identity, fields, 120)
    finally:
        port.close()
    print(json.dumps({"status": "plan_acknowledged", "awaiting_device_confirmation": True}))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        print(json.dumps({"status": "plan_incomplete", "error": str(error)}), file=sys.stderr)
        raise SystemExit(1)
