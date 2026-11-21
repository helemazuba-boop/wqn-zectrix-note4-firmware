#!/usr/bin/env python3
"""Exercise candidate admission, staging VFS failures and the physical USB protocol through host ports."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from capture_recovery_evidence import ProcessLines
from send_recovery_candidate import exchange, verify_export
from test_recovery_candidate import ROOT, SHA, HostTests
from test_recovery_plan import bundle
from test_storage_recovery import RTOS

MUTATIONS = {
    "ignore-readback-digest": ("if (digest != expected)", "if (digest != expected && false)"),
    "ignore-capacity": ("if (used > total || bytes > total-used)", "if ((used > total || bytes > total-used) && false)"),
}


def build(directory, mutation, sdk):
    stubs = {
        "sdkconfig.h": "#pragma once\n",
        "freertos/FreeRTOS.h": RTOS,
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
    stage = ROOT / "main/runtime/recovery_candidate_stage.cpp"
    if mutation:
        old, new = MUTATIONS[mutation]
        content = stage.read_text()
        assert content.count(old) == 1
        stage = directory / stage.name
        stage.write_text(content.replace(old, new))
    target = directory / "candidate-stage"
    subprocess.run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fno-pie", "-no-pie",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-I"+str(directory), "-I"+str(ROOT/"main"),
        "-I"+str(ROOT/"components/recovery_usb/include"), "-I"+str(sdk/"components/esp_common/include"),
        str(ROOT/"scripts/testdata/recovery_candidate_stage.cpp"), str(stage),
        str(ROOT/"main/runtime/recovery_candidate.cpp"), str(ROOT/"main/services/storage_recovery_candidate.cpp"),
        "-lcrypto", "-o", str(target),
        *[f"-Wl,--wrap={call}" for call in ("open", "write", "read", "fsync", "close", "stat", "fstat", "unlink")],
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
        host = HostTests()
        host.setUp()
        try:
            for domain in ("word", "note"):
                host.manifest["domain"] = domain
                host.save()
                proc = subprocess.Popen([str(binary), manifest], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=None, bufsize=0, env=env)
                io = ProcessLines(proc)
                try:
                    result = exchange(io, expected, host.candidate, host.pin, domain, 10)
                finally:
                    io.close()
                assert proc.returncode == 0 and result["wire_bytes"] > 512
                assert result["status"] == "candidate_staged" and result["installation_ready"] is False, result
        finally:
            host.doCleanups()
    print("Host candidate exchange: verified export, real Word/Note USB receiver, persisted readback digest")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
