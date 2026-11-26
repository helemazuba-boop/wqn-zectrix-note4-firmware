#!/usr/bin/env python3
"""Exercise candidate admission, staging VFS failures and the physical USB protocol through host ports."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from capture_recovery_evidence import ProcessLines
from outbox_candidate import generate
from send_recovery_candidate import exchange, verify_export
from test_outbox_candidate import CandidateTests
from test_recovery_candidate import ROOT, SHA
from test_recovery_plan import bundle
from test_recovery_session_source import session_codecs
from test_storage_recovery import RTOS
from test_storage_schema import SLEEP

MUTATIONS = {
    "ignore-reconstructed-copy-pin": ("recovery_journal_source.cpp",
        "pin.bytes!=file.size || pin.sha256!=file.sha256",
        "pin.bytes!=file.size"),
    "ignore-reconstructed-location": ("recovery_journal_source.cpp",
        "if (!claim.found || (claim.group==RecoveryJournalGroup::kSuspended && !claim.suspension_found))",
        "if (claim.group==RecoveryJournalGroup::kSuspended && !claim.suspension_found)"),
    "skip-target-readback": ("recovery_install_material.cpp",
        "if ((error=ReadTarget(target,budget,state))!=ESP_OK) return error;\n    return state&desired?ESP_OK:ESP_ERR_INVALID_STATE;",
        "return ESP_OK;"),
    "skip-install-readback": ("recovery_install_material.cpp",
        "return VerifyRetainedRecoveryInstallMaterialOnOwner(plan.sha256,budget);", "return ESP_OK;"),
    "skip-install-ack-match": ("recovery_install_material.cpp",
        "std::strcmp(id(*match),key)!=0", "(std::strcmp(id(*match),key)!=0 && false)"),
    "ignore-repair-hold": ("recovery_candidate_stage.cpp",
        "if (repair.status.phase != StorageRepairPhase::kNone)", "if (false)"),
    "ignore-readback-digest": ("recovery_candidate_stage.cpp", "if (digest != expected)", "if (digest != expected && false)"),
    "ignore-capacity": ("recovery_candidate_stage.cpp", "if (used > total || bytes > total-used)",
                        "if ((used > total || bytes > total-used) && false)"),
    "ignore-candidate-terminal-conflicts": ("recovery_candidate_journal.cpp",
        "if (terminal_conflicts.test(slot))", "if (terminal_conflicts.test(slot) && false)"),
    "ignore-candidate-journal-prefix": ("recovery_candidate_journal.cpp",
        "if (digest != original.journal_source.selected.sha256)",
        "if (digest != original.journal_source.selected.sha256 && false)"),
    "ignore-manifest-file-pins": ("recovery_candidate_metadata.cpp",
        "files_[index].bytes==actual.bytes && files_[index].sha256==actual.sha256", "true"),
    "ignore-proof-request-order": ("recovery_candidate_metadata.cpp",
        "return total==proposals_ && selected==matching_ && ordered_ids==ordered_ids_;", "(void)ordered_ids; return total==proposals_ && selected==matching_;"),
    "ignore-relocated-source-pins": ("recovery_candidate_metadata.cpp",
        "if (native.relocated && (!descriptor_bound_ || (shuffle && !eligibility_bound_))) return false;",
        "if (native.relocated && (!descriptor_bound_ || (shuffle && !eligibility_bound_)) && false) return false;"),
    "skip-checkpoint-projection": ("recovery_candidate_checkpoint.cpp",
        "error=ReplayRecoveryNoteJournal(source.journal,*source.checkpoint_note_source,budget,&replayed,&replay,&projection);",
        "(void)projection; error=ReplayRecoveryNoteJournal(source.journal,*source.checkpoint_note_source,budget,&replayed,&replay);"),
}


def build(directory, mutation, sdk):
    stubs = {
        "sdkconfig.h": "#pragma once\n",
        "esp_heap_caps.h": "#pragma once\n#include <cstdlib>\n"
                           "constexpr unsigned MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2;\n"
                           "inline void* heap_caps_malloc(size_t n,unsigned){return std::malloc(n);}\n"
                           "inline void heap_caps_free(void* p){std::free(p);}\n",
        "freertos/FreeRTOS.h": RTOS,
        "runtime/sleep_coordinator.h": SLEEP.replace('#include "schema_ports.h"',
            "bool HostAcquireLease();\nvoid HostReleaseLease();"),
        "freertos/task.h": '#pragma once\n#include "freertos/FreeRTOS.h"\n',
        "esp_spiffs.h": '#pragma once\n#include <cstddef>\n#include "esp_err.h"\n'
                        "bool esp_spiffs_mounted(const char*);\n"
                        "esp_err_t esp_spiffs_info(const char*,size_t*,size_t*);\n",
        "esp_random.h": "#pragma once\n#include <cstddef>\nvoid esp_fill_random(void*,size_t);\n",
        "esp_timer.h": "#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n",
        "mbedtls/sha256.h": SHA,
    }
    for name, content in stubs.items():
        target = directory / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content)
    runtime = ROOT / "main/runtime"
    sources = {name: runtime / name for name in (
        "recovery_candidate_stage.cpp", "recovery_candidate_journal.cpp", "recovery_candidate_checkpoint.cpp",
        "recovery_candidate_metadata.cpp", "recovery_install_material.cpp", "recovery_install_evidence.cpp",
        "recovery_journal_source.cpp", "recovery_reconstructed_candidate.cpp",
    )}
    if mutation:
        filename, old, new = MUTATIONS[mutation]
        original = sources[filename]
        content = original.read_text()
        assert content.count(old) == 1
        replacement = directory / filename
        replacement.write_text(content.replace(old, new))
        sources[filename] = replacement
    rom = sdk / "components/esp_rom"
    crc = directory / "esp_rom_crc.o"
    subprocess.run(["gcc", "-I"+str(rom/"include"), "-c", str(rom/"linux/esp_rom_crc.c"),
                    "-o", str(crc)], check=True, timeout=30)
    target = directory / "candidate-stage"
    subprocess.run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fno-pie", "-no-pie",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-I"+str(directory), "-I"+str(ROOT/"main"),
        "-I"+str(ROOT/"components/recovery_usb/include"), "-I"+str(sdk/"components/esp_common/include"),
        "-I"+str(rom/"include"), "-I"+str(ROOT/"components/device_protocol/include"),
        *(f'-DWQN_{domain}_SCHEMA_SHA256="host"' for domain in
          ("DEVICE_CONTROL", "WORD_STUDY", "NOTE_STUDY", "OUTBOX_RECEIPTS")),
        str(ROOT/"scripts/testdata/recovery_candidate_stage.cpp"), *map(str, sources.values()),
        str(ROOT/"main/runtime/recovery_candidate.cpp"), str(ROOT/"main/services/storage_recovery_candidate.cpp"),
        str(ROOT/"main/runtime/recovery_journal.cpp"),
        str(ROOT/"main/runtime/recovery_descriptor_binding.cpp"),
        str(ROOT/"main/runtime/bounded_word_eligibility.cpp"),
        str(ROOT/"main/runtime/recovery_material_policy.cpp"),
        *session_codecs(directory), str(crc),
        "-lcrypto", "-o", str(target),
        *[f"-Wl,--wrap={call}" for call in ("open", "write", "read", "fsync", "close", "stat", "fstat", "unlink", "rename", "lseek")],
    ], check=True, timeout=60)
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=MUTATIONS)
    args = parser.parse_args()
    sdk = Path(os.environ.get("IDF_PATH", "/home/unknow/esp/esp-idf-v5.5"))
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1")
    with tempfile.TemporaryDirectory(prefix="wqn-candidate-stage-") as folder:
        directory = Path(folder)
        binary = build(directory, args.mutation, sdk)
        run = subprocess.run([str(binary)], timeout=10, env=env)
        if run.returncode or args.mutation:
            return run.returncode

        exported, manifest = bundle(directory)
        expected = verify_export(exported, manifest)
        CandidateTests.setUpClass()
        try:
            for domain, inputs, crossing in (
                ("word", ("wsq.v1", "wout.v1"), None),
                ("note", ("nses.v1", "nout.v1"), None),
                ("word", ("wsq.v1", "wsr.v1", "wout.v1"), None),
                ("word", (), (6, False)),
                ("word", (), (42, True)),
            ):
                host = CandidateTests()
                try:
                    if crossing:
                        _, session, descriptor, eligibility = host.cross_window_context(*crossing)
                        inputs = (session, "wout.v1", descriptor, eligibility)
                    elif domain == "note":
                        host.note_context()
                    elif len(inputs) == 3:
                        host.multi_word_context()
                    else:
                        host.context()
                    host.generate()
                    source = host.case.bundle
                    args = [str(binary), manifest, *(name if name == "-" else str(source / name) for name in inputs)]
                    proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                            stderr=None, bufsize=0, env=env)
                    io = ProcessLines(proc)
                    try:
                        result = exchange(io, expected, host.output, host.pin, domain, 10)
                    finally:
                        io.close()
                    assert proc.returncode == 0 and result["wire_bytes"] > 512, (inputs, proc.returncode, result)
                    assert result["status"] == "candidate_staged" and result["installation_ready"] is False, result
                finally:
                    host.doCleanups()
            for domain, count in (('word', 36), ('note', 3)):
                host = CandidateTests()
                try:
                    if domain == 'word':
                        host.damaged_pages(domain, count)
                    else:
                        host.damaged_context(domain)
                    prepared = generate(*host.common,host.output,rebuild_damaged=True)
                    args = [str(binary),manifest,'--reconstructed',str(host.case.bundle),domain,str(count)]
                    proc = subprocess.Popen(args,stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                                            stderr=None,bufsize=0,env=env)
                    io = ProcessLines(proc)
                    try:
                        result = exchange(io,expected,host.output,prepared['candidate_manifest_sha256'],domain,20)
                    finally:
                        io.close()
                    assert proc.returncode == 0 and result['status'] == 'candidate_staged', (domain, result)
                finally:
                    host.doCleanups()
        finally:
            CandidateTests.tearDownClass()
    print("Host candidate exchange: Word/Note, two-session Word and sequential/shuffle cross-window Word producers, "
          "USB staging, device checkpoint review, and damaged Word/Note source census")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
