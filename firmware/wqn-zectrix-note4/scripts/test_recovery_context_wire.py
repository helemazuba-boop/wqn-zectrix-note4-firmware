#!/usr/bin/env python3
"""Exercise the native recovery context parser against shared database pages."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SDK = Path(os.environ.get("IDF_PATH", "/home/unknow/esp/esp-idf-v5.5"))
SPEC = ROOT / "contracts/outbox-recovery-context-v1"
PAGES = SPEC / "pages.json"

def main():
    manifest = json.loads((SPEC / "manifest.json").read_text())
    assert set(manifest) == {"request.schema.json", "data.schema.json", "pages.json"}
    for name, digest in manifest.items():
        assert hashlib.sha256((SPEC / name).read_bytes()).hexdigest() == digest, name
    assert hashlib.sha256(PAGES.read_bytes()).hexdigest() == (SPEC / "pages.sha256").read_text().strip()
    parser = ROOT / "components/device_protocol"
    sdk_json = SDK / "components/json/cJSON"
    common = ["-O1", "-g", "-Wall", "-Wextra", "-Werror",
              "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-pie"]
    with tempfile.TemporaryDirectory(prefix="wqn-recovery-context-") as tmp:
        folder = Path(tmp)
        (folder / "sdkconfig.h").write_text("#pragma once\n")
        subprocess.run(["gcc", "-std=c11", *common, "-c", str(sdk_json / "cJSON.c"),
                        "-o", str(folder / "cjson.o")], check=True, timeout=30)
        target = folder / "recovery-context"
        subprocess.run(["g++", "-std=c++20", *common, "-no-pie",
                        "-I" + str(folder), "-I" + str(parser / "include"), "-I" + str(sdk_json),
                        "-I" + str(SDK / "components/esp_common/include"),
                        '-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="host-fixture"',
                        str(parser / "outbox_recovery_context.cpp"),
                        str(ROOT / "scripts/testdata/recovery_context_wire.cpp"), str(folder / "cjson.o"),
                        "-o", str(target)], check=True, timeout=45)
        subprocess.run([str(target), str(PAGES)], check=True, timeout=45,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
                            "UBSAN_OPTIONS": "halt_on_error=1"})

if __name__ == "__main__":
    main()
