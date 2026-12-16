#!/usr/bin/env python3
"""Recovery plan ports, durable logical export input, and host/device wire interoperability."""

import argparse
import json
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import tempfile
from types import SimpleNamespace

from capture_recovery_evidence import ProcessLines
from send_recovery_verification_plan import batch_from_bundle, damaged_from_bundle, exchange, plan_from_bundle
from outbox_forensics import journal_crc
import storage_evidence_receive as logical
from test_storage_recovery import RTOS
from test_binary_outbox_recovery import ERR

ROOT = Path(__file__).resolve().parents[1]
CAPTURE, MAC, ELF = "11"*16, "22"*6, "33"*32
SID = "00112233-4455-6677-8899-aabbccddeeff"
STEM = SID.replace("-", "")[:24]


def bundle(directory, extra=None):
    wire = directory / "export.wqe"
    frames = []

    def append(kind, body):
        frames.append(logical.HEADER.pack(b"WQE1", kind, len(body), len(frames)) + body)

    identity = bytes.fromhex(CAPTURE+MAC+ELF) + struct.pack("<iIIBiB", 0, 3, 0, 0, 0, 1)
    append(1, identity)
    contents = {"wsh.v1": b"session", "wout.v1": b"", "wout.rec": b"interrupted",
                f"wl{STEM}.bak": b"descriptor", f"we{STEM}.v1": b"round"}
    contents.update(extra or {})
    files = sorted(set(logical.FIXED) | contents.keys())
    entries = [(0, name, contents.get(name)) for name in files] + [(1, name, None) for name in sorted(logical.KEYS)]
    for number, (domain, name, body) in enumerate(entries, 1):
        exists = body is not None
        body = body or b""
        encoded = name.encode()
        append(2, logical.ENTITY.pack(number, domain, int(exists), 0, 0, len(body), len(encoded)) + encoded)
        for offset in range(0, len(body), 384):
            append(3, struct.pack("<HQ", number, offset) + body[offset:offset+384])
        append(4, struct.pack("<HQ32si", number, len(body), hashlib.sha256(body).digest(), 0))
    digest = hashlib.sha256(b"".join(frames)).digest()
    append(5, logical.FINISH.pack(len(entries), sum(len(body) for body in contents.values() if body is not None), 0, digest, 1, 1))
    wire.write_bytes(b"".join(frames))
    output = directory / "bundle"
    receipt = logical.receive(wire, output, CAPTURE, MAC, ELF)
    return output, receipt["manifest_sha256"]


def build(temp, mutation):
    headers = {
        "esp_err.h": ERR + "\nconstexpr int ESP_ERR_TIMEOUT=263;\n",
        "esp_random.h": "#pragma once\n#include <cstddef>\nvoid esp_fill_random(void*,size_t);\n",
        "esp_timer.h": "#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n",
        "freertos/FreeRTOS.h": RTOS,
        "freertos/task.h": '#pragma once\n#include "freertos/FreeRTOS.h"\n',
    }
    for name, text in headers.items():
        path = temp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
    original = ROOT / "main/services/storage_recovery_plan.cpp"
    if mutation:
        source = original.read_text()
        condition = "line.substr(2,challenge.size())!=std::string_view(challenge.data(),challenge.size())"
        if source.count(condition) != 1:
            raise RuntimeError("plan challenge mutation boundary drift")
        original = temp / original.name
        original.write_text(source.replace(condition, "false"))
    binary = temp / "native"
    subprocess.run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fno-pie", "-no-pie",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-I"+str(temp), "-I"+str(ROOT/"main"), "-I"+str(ROOT/"components/recovery_usb/include"),
        "-I"+str(ROOT/"components/device_protocol/include"),
        str(ROOT/"scripts/testdata/storage_recovery_plan.cpp"), str(original), "-o", str(binary),
    ], check=True, timeout=60)
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=("ignore-challenge",))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="wqn-recovery-plan-") as directory:
        temp = Path(directory)
        binary = build(temp, args.mutation)
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1")
        result = subprocess.run([str(binary)], timeout=10, env=env)
        if result.returncode or args.mutation:
            return result.returncode

        output, digest = bundle(temp)
        arguments = SimpleNamespace(bundle=output, manifest_sha256=digest, kind="local-word", mode="shuffle",
            user_id=SID, device_id=SID, session_id=SID, eligibility_round=SID, session_backup=False,
            journal_role="P", descriptor_backup=True, eligibility_backup=False)
        for role in ("P", "R"):
            arguments.journal_role = role
            identity, fields = plan_from_bundle(arguments)
            assert identity == tuple(part.encode() for part in (CAPTURE, MAC, ELF, digest))
            assert len(fields)+42 <= 512
            if role == "R":
                assert fields.split()[6] == b"R0000000b" + hashlib.sha256(b"interrupted").hexdigest().encode()
            process = subprocess.Popen([str(binary), digest, role], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=None, bufsize=0, env=env)
            io = ProcessLines(process)
            try:
                exchange(io, identity, fields, 4)
            finally:
                io.close()
            assert process.returncode == 0
        second_sid = "11111111-1111-1111-1111-111111111112"
        damage = temp / "damage"
        damage.mkdir()
        frame = bytearray(200)
        struct.pack_into("<IHB", frame, 0, 0x424f5157, 1, 1)
        struct.pack_into("<Q", frame, 12, 3)
        frame[24:43] = b"request-original-03"
        frame[89:125] = SID.encode()
        frame[126:162] = second_sid.encode()
        frame[163:183] = b"2026-11-21T03:04:05Z"
        struct.pack_into("<I", frame, 196, journal_crc(frame[:196]))
        journal = bytes(200) + frame
        export, damage_digest = bundle(damage, {"wsq.v1": b"session", "wout.v1": journal, "wout.rec": None})
        review = damage / "plan.json"
        review.write_text(json.dumps(dict(expected_actor=dict(user_id=SID, device_id=SID),
            installation_ready=False, repair_authorized=False, damaged_journal_review=dict(state="read_only_review",
            repair_authorized=False,
            copies={"wout.v1": dict(state="damaged", bytes=len(journal), sha256=hashlib.sha256(journal).hexdigest()),
                    "wout.rec": dict(state="absent"), "wout.bak": dict(state="absent")},
            facts=[dict(state="requires_device_recheck", session_id=SID, request_id="request-original-03",
                        sequence=3, canonical_observation_id=second_sid, sources=[dict(file="wout.v1", offset=200,
                                                  sha256=hashlib.sha256(frame).hexdigest())])]))))
        selection = SimpleNamespace(**vars(arguments))
        selection.bundle, selection.manifest_sha256 = export, damage_digest
        selection.kind, selection.mode = "word", "sequential"
        selection.eligibility_round, selection.descriptor_backup = None, False
        selection.damaged_review, selection.damaged_page = review, 1
        selection.review_sha256 = hashlib.sha256(review.read_bytes()).hexdigest()
        identity, fields, frames = damaged_from_bundle(selection)
        process = subprocess.Popen([str(binary), damage_digest, "D"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=None, bufsize=0, env=env)
        io = ProcessLines(process)
        try:
            exchange(io, identity, fields, 4, damaged_frames=frames)
        finally:
            io.close()
        assert process.returncode == 0
        multi = temp / "multi"
        multi.mkdir()
        batch_export, batch_digest = bundle(multi, {"wsq.v1": b"another", "nses.v1": b"session"})
        spec = multi / "sessions.json"
        spec.write_text(json.dumps([
            dict(kind="local-word", mode="shuffle", session_id=SID, descriptor_backup=True, eligibility_round=SID),
            dict(kind="word", mode="sequential", session_id=second_sid),
        ]))
        multiple = SimpleNamespace(bundle=batch_export, manifest_sha256=batch_digest, sessions_file=spec,
            candidate_manifest_sha256="cc"*32, user_id=SID, device_id=SID, journal_role="P")
        batch_identity, rows = batch_from_bundle(multiple)
        process = subprocess.Popen([str(binary), batch_digest, "M"], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=None, bufsize=0, env=env)
        io = ProcessLines(process)
        try:
            exchange(io, batch_identity, rows, 4, multiple.candidate_manifest_sha256)
        finally:
            io.close()
        assert process.returncode == 0
        spec.write_text(json.dumps([dict(kind="note", mode="sequential", session_id=SID)]))
        multiple.reconstructed = True
        rebuilt_identity, rows = batch_from_bundle(multiple)
        process = subprocess.Popen([str(binary), batch_digest, "C"], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=None, bufsize=0, env=env)
        io = ProcessLines(process)
        try:
            exchange(io, rebuilt_identity, rows, 4, multiple.candidate_manifest_sha256, reconstructed=True)
        finally:
            io.close()
        assert process.returncode == 0

        wrong = (identity[0], b"33"*6, *identity[2:])
        process = subprocess.Popen([str(binary), digest, "R"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=None, bufsize=0, env=env)
        io = ProcessLines(process)
        try:
            exchange(io, wrong, fields, 4)
        except ValueError as error:
            assert "differs from the verified logical export" in str(error)
        else:
            raise AssertionError("wrong offer admitted")
        finally:
            io.close()
        assert process.returncode == 1
        (output/"files/wout.rec").write_bytes(b"interrupteD")
        try:
            plan_from_bundle(arguments)
        except ValueError as error:
            assert "evidence bytes differ" in str(error)
        else:
            raise AssertionError("changed export admitted")
    print("Recovery plan host: single and two-session bundle pins reach production receiver; wrong device and changed bundle rejected")
    print("Recovery plan host: damaged review source offsets and raw pins reach production receiver")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
