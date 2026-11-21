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
from types import SimpleNamespace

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


def evidence_from_bundle(args):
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

    return expected_offer, files


def plan_fields(args, files):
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
    return " ".join(fields).encode("ascii")


def plan_from_bundle(args):
    identity, files = evidence_from_bundle(args)
    return identity, plan_fields(args, files)


def batch_from_bundle(args):
    pin(args.candidate_manifest_sha256, 32)
    raw = read_bound(args.sessions_file, 8192)
    specs = json.loads(raw, object_pairs_hook=unique_fields)
    if not isinstance(specs, list) or not 2 <= len(specs) <= len(WORD_MODES):
        raise ValueError("a batch requires two to seven Word sessions in checkpoint order")
    identity, files = evidence_from_bundle(args)
    required = {"kind", "mode", "session_id"}
    flags = {"session_backup", "descriptor_backup", "eligibility_backup"}
    modes, ids, rows = set(), set(), []
    for spec in specs:
        if (not isinstance(spec, dict) or not required <= spec.keys() or
            not spec.keys() <= required | flags | {"eligibility_round"} or
            any(type(spec.get(flag, False)) is not bool for flag in flags) or
            any(not isinstance(spec[key], str) for key in required) or
            spec["kind"] not in ("word", "local-word") or spec["mode"] in modes or
            spec["session_id"].lower() in ids or
            ("eligibility_round" in spec and not isinstance(spec["eligibility_round"], str))):
            raise ValueError("invalid or repeated batch session")
        options = {flag: False for flag in flags}
        options["eligibility_round"] = None
        options.update(spec)
        row = SimpleNamespace(**vars(args))
        for name, value in options.items():
            setattr(row, name, value)
        rows.append(plan_fields(row, files))
        modes.add(spec["mode"])
        ids.add(spec["session_id"].lower())
    return identity, rows


def unique_fields(pairs):
    fields = {}
    for key, value in pairs:
        if key in fields:
            raise ValueError("duplicate batch session field")
        fields[key] = value
    return fields


def exchange(io, identity, fields, timeout, candidate_manifest=None):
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
            if candidate_manifest is None:
                io.write(b"WQVP1 P " + challenge + b" " + fields + b"\n")
            else:
                digest = pin(candidate_manifest, 32).hex().encode("ascii")
                io.write(b"WQVP1 B " + challenge + f" {len(fields)} ".encode("ascii") + digest + b"\n")
                for session in fields:
                    io.write(b"WQVP1 P " + challenge + b" " + session + b"\n")
                io.write(b"WQVP1 E " + challenge + b"\n")
            expected_ack = b"WQVP1 A " + challenge
    raise TimeoutError("device did not acknowledge the verification plan")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--windows-port", required=True)
    parser.add_argument("--bundle", required=True, type=Path)
    parser.add_argument("--manifest-sha256", required=True)
    parser.add_argument("--kind", choices=("word", "local-word", "note"))
    parser.add_argument("--mode", choices=WORD_MODES + ("recent",))
    for name in ("user-id", "device-id"):
        parser.add_argument("--" + name, required=True)
    for name in ("session", "descriptor", "eligibility"):
        parser.add_argument(f"--{name}-backup", action="store_true")
    journal = parser.add_mutually_exclusive_group()
    journal.add_argument("--journal-backup", dest="journal_role", action="store_const", const="B",
                         help="select the published .bak journal")
    journal.add_argument("--journal-recovery", dest="journal_role", action="store_const", const="R",
                         help="select the published .rec journal")
    parser.set_defaults(journal_role="P")
    parser.add_argument("--session-id")
    parser.add_argument("--eligibility-round")
    parser.add_argument("--sessions-file", type=Path, help="JSON array of Word sessions in candidate checkpoint order")
    parser.add_argument("--candidate-manifest-sha256", help="bind a batch to the candidate already staged on the device")
    args = parser.parse_args()
    if args.sessions_file:
        if (not args.candidate_manifest_sha256 or args.kind or args.mode or args.session_id or
            args.session_backup or args.descriptor_backup or args.eligibility_backup or args.eligibility_round):
            parser.error("use --sessions-file with --candidate-manifest-sha256 and per-session options in the file")
        identity, fields = batch_from_bundle(args)
    else:
        if not (args.kind and args.mode and args.session_id) or args.candidate_manifest_sha256:
            parser.error("the single-session plan needs --kind, --mode and --session-id")
        identity, fields = plan_from_bundle(args)
    port = open_port(args.windows_port)
    try:
        exchange(port, identity, fields, 120, args.candidate_manifest_sha256)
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
