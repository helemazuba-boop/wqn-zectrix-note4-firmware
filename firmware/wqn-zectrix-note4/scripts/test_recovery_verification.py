#!/usr/bin/env python3
"""Exercise the recovery round coordinator and native journal policy through host ports."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_outbox_forensics import function
from test_recovery_candidate import SHA
from test_storage_recovery import RTOS

ROOT = Path(__file__).resolve().parents[1]
MUTATIONS = {
    "skip-install-archive-recheck": (
        "round.staged.install_plan_error=RecheckStorageRecoveryExportOnOwner(\n"
        "                        round.exported, round.budget.cancelled, round.budget.context, round.budget.deadline_us);",
        "round.staged.install_plan_error=ESP_OK;",
    ),
    "ignore-install-rollback-digest": (
        "hash.Add(target.before.sha256);",
        "/* discarded rollback bytes fingerprint */",
    ),
    "ignore-receipt-observation-id": (
        "round.dispositions.Add(lower);",
        "/* discarded authenticated receipt identity */",
    ),
    "skip-damaged-fingerprint-recheck": (
        "round.rechecked.fingerprint=round.admitted.fingerprint;",
        "round.rechecked.fingerprint=fingerprint;",
    ),
    "allow-unconfirmed-candidate-acks": (
        "round.matched_candidate_acks!=round.candidate_journal.acknowledgements",
        "(round.matched_candidate_acks!=round.candidate_journal.acknowledgements && false)",
    ),
    "skip-candidate-spool-recheck": (
        "RecheckRecoveryCandidateStageOnOwner(*round.candidate,\n                round.CandidateBudget())",
        "ESP_OK",
    ),
    "duplicate-receipts": (
        "if(round.native->material_policy.duplicate_observations[source_index])continue;",
        "/* incorrectly query recurring receipt IDs */",
    ),
    "skip-batch-original-recheck": (
        "round.admitted.fingerprint!=batch.fingerprints[i]",
        "(round.admitted.fingerprint!=batch.fingerprints[i] && false)",
    ),
    "skip-batch-ack-coverage": (
        "combined.candidate_acknowledgements!=total_acks || seen>source_observations",
        "seen>source_observations",
    ),
    "skip-source-recheck": (
        "round.rechecked.fingerprint!=round.admitted.fingerprint",
        "false",
    ),
    "ignore-receipt-time": (
        "!SameInstant(View(receipt.occurred_at),row.occurred_at(domain))",
        "(SameInstant(View(receipt.occurred_at),row.occurred_at(domain)) && false)",
    ),
    "ignore-retained-candidate": (
        "!values::SameUuid(View(candidate.item_id),View(local.item_id))",
        "false",
    ),
    "use-policy-version-as-ordering": (
        'if(ordering==word::Ordering::kSequential)return "sequential";',
        'if(ordering==word::Ordering::kSequential)return "sequential_v1";',
    ),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=MUTATIONS)
    args = parser.parse_args()
    sdk = Path(os.environ.get("IDF_PATH", "/home/unknow/esp/esp-idf-v5.5"))
    protocol = ROOT / "components/device_protocol"
    with tempfile.TemporaryDirectory(prefix="wqn-recovery-verification-") as folder:
        temp = Path(folder)
        headers = {
            "sdkconfig.h": "#pragma once\n",
            "mbedtls/sha256.h": SHA + "\n#include <openssl/sha.h>\n"
                "inline int mbedtls_sha256(const unsigned char* p,size_t n,unsigned char* out,int) "
                "{return SHA256(p,n,out) ? 0 : 1;}\n",
            "esp_timer.h": "#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n",
            "esp_heap_caps.h": (
                "#pragma once\n#include <cstddef>\nconstexpr unsigned MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2;\n"
                "void* heap_caps_malloc(size_t,unsigned);\nvoid heap_caps_free(void*);\n"
            ),
            "freertos/FreeRTOS.h": RTOS,
            "freertos/task.h": '#pragma once\n#include "freertos/FreeRTOS.h"\n',
        }
        for name, body in headers.items():
            path = temp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(body)

        # Pull only the real public enum mappings, which have no JSON or I/O
        # dependencies. The history wire decoder has its own production tests.
        names = temp / "protocol_names.cpp"
        mapping = []
        for domain in ("word", "note"):
            source = (protocol / f"{domain}_study.cpp").read_text()
            mapping.extend([
                f'#include "device_protocol/{domain}_study.h"',
                f"namespace wqn::protocol::{domain}_study_v1 {{",
                *(function(source, f"const char* {name}(") for name in
                  ("ModeName", "CandidatePolicyVersionName", "ObservationActionName")),
                "}",
            ])
        word_store = (ROOT / "main/word_study_store.cpp").read_text()
        note_store = (ROOT / "main/note_store.cpp").read_text()
        mapping.extend([
            '#include "word_study_store.h"',
            '#include "note_store.h"',
            "namespace {",
            function(word_store, "struct SessionPaths {") + ";",
            function(word_store, "bool GetSessionPaths("),
            *(line for line in note_store.splitlines() if line.startswith(
                ("constexpr char kSessionPath[]", "constexpr char kSessionBackupPath[]"))),
            "}",
            "namespace wqn {",
            function(word_store, "const char* RetainedWordSessionPath("),
            function(note_store, "const char* RetainedNoteSessionPath("),
            "}",
        ])
        names.write_text("\n".join(mapping) + "\n")

        production = ROOT / "main/services/storage_recovery_verification.cpp"
        if args.mutation:
            source = production.read_text()
            old, new = MUTATIONS[args.mutation]
            if source.count(old) != 1:
                raise RuntimeError(f"Mutation boundary changed for {args.mutation}")
            production = temp / production.name
            production.write_text(source.replace(old, new))
        flags = [
            "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", "-fno-omit-frame-pointer", "-fno-pie",
        ]
        rom = sdk / "components/esp_rom"
        crc = temp / "sdk_crc.o"
        subprocess.run([
            "gcc", *flags, "-I" + str(rom / "include"), "-c",
            str(rom / "linux/esp_rom_crc.c"), "-o", str(crc),
        ], check=True, timeout=30)
        binary = temp / "recovery-verification"
        subprocess.run([
            "g++", "-std=c++17", *flags, "-no-pie", "-I" + str(temp), "-I" + str(ROOT / "main"),
            "-I" + str(protocol / "include"), "-I" + str(sdk / "components/esp_common/include"),
            "-I" + str(rom / "include"),
            *(f'-DWQN_{domain}_SCHEMA_SHA256="host"' for domain in
              ("DEVICE_CONTROL", "WORD_STUDY", "NOTE_STUDY", "OUTBOX_RECEIPTS")),
            str(ROOT / "main/runtime/recovery_journal.cpp"),
            str(ROOT / "main/runtime/recovery_material_policy.cpp"),
            str(ROOT / "main/runtime/recovery_install_evidence.cpp"),
            str(ROOT / "scripts/testdata/recovery_verification.cpp"),
            str(production), str(names), str(crc), "-lcrypto", "-o", str(binary),
        ], check=True, timeout=60)
        return subprocess.run([str(binary)], timeout=30, env={
            **os.environ, "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1",
        }).returncode


if __name__ == "__main__":
    raise SystemExit(main())
