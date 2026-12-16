#!/usr/bin/env python3
"""Production OTA inspector/confirmation with installed SDK selection, CRC, getter.

Partition storage, mmap, app inventory and metadata writes are explicit ports.
No real flash or bootloader is executed.
"""
import argparse
import os
import sys
from pathlib import Path
import subprocess
import tempfile
from test_audio_runtime import function


def main():
    if sys.byteorder != 'little':
        raise RuntimeError('OTA native wire fixture requires a little-endian host')
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--confirmation-source', type=Path, default=root/'main/main.cpp')
    parser.add_argument('--mutation', choices=('collapse-read-error', 'first-current-entry', 'skip-confirm-selection'))
    args = parser.parse_args()
    sdk = Path(os.environ.get('IDF_PATH', '/home/unknow/esp/esp-idf-v5.5'))
    ota = (sdk/'components/app_update/esp_ota_ops.c').read_text()
    select = (sdk/'components/bootloader_support/src/bootloader_common_loader.c').read_text()
    crc = (sdk/'components/esp_rom/patches/esp_rom_crc.c').read_text()
    definitions = (sdk/'components/bootloader_support/include/esp_flash_partitions.h').read_text()
    start = definitions.rfind('typedef enum {', 0, definitions.index('ESP_OTA_IMG_NEW'))
    end = definitions.index('} esp_ota_select_entry_t;', start)+len('} esp_ota_select_entry_t;')
    types = definitions[start:end]
    table_start = crc.index('static const uint32_t crc32_le_table[256]')
    table = crc[table_start:crc.index('};', table_start)+2]
    bodies = '\n'.join(function(select, signature) for signature in (
        'uint32_t bootloader_common_ota_select_crc(', 'bool bootloader_common_ota_select_invalid(',
        'bool bootloader_common_ota_select_valid(', 'int bootloader_common_get_active_otadata(',
        'int bootloader_common_select_otadata('))
    bodies += '\n'+'\n'.join(function(ota, signature) for signature in (
        'static bool is_ota_partition(', 'static const esp_partition_t *read_otadata(',
        'esp_err_t esp_ota_get_state_partition('))
    bodies = table+'\n'+function(crc, 'uint32_t esp_rom_crc32_le(')+'\n'+bodies
    inspector = (root/'main/runtime/ota_boot_state.cpp').read_text()
    confirm = function(args.confirmation_source.read_text(), 'esp_err_t ConfirmRunningApp(')
    if args.mutation == 'collapse-read-error':
        old = 'if (read != ESP_OK) return read;'
        new = 'if (read != ESP_OK) { result.kind=OtaBootKind::kBlankSerial; *out=result; return ESP_OK; }'
        assert inspector.count(old) == 1
        inspector = inspector.replace(old, new)
    elif args.mutation == 'first-current-entry':
        old = 'entry.ota_seq > result.running_sequence'
        assert inspector.count(old) == 1
        inspector = inspector.replace(old, 'false')
    elif args.mutation == 'skip-confirm-selection':
        old = '''if (before.selected == nullptr || before.running == nullptr ||
        before.selected->address != before.running->address ||
        before.selected_entry != before.running_entry)'''
        assert confirm.count(old) == 1
        confirm = confirm.replace(old, 'if (false)')
    ports = (root/'scripts/testdata/ota_boot_state_ports.h').read_text().replace('@@SDK_TYPES@@', types)
    fixture = (root/'scripts/testdata/ota_boot_state.cpp').read_text().replace('@@CONFIRM@@', confirm)
    with tempfile.TemporaryDirectory(prefix='wqn-ota-state-') as name:
        directory = Path(name)
        (directory/'ports.h').write_text(ports)
        for header in ('esp_ota_ops.h', 'esp_err.h', 'esp_partition.h', 'bootloader_common.h'):
            (directory/header).write_text('#pragma once\n#include "ports.h"\n')
        (directory/'sdk.c').write_text('#include "ports.h"\n'+bodies)
        (directory/'inspector.cpp').write_text(inspector)
        (directory/'main.cpp').write_text(fixture)
        common = ['-I', str(directory), '-I', str(root/'main')]
        subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', *common,
                        '-c', str(directory/'sdk.c'), '-o', str(directory/'sdk.o')], check=True, timeout=30)
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *common,
                        str(directory/'main.cpp'), str(directory/'inspector.cpp'), str(directory/'sdk.o'),
                        '-o', str(directory/'test')], check=True, timeout=30)
        return subprocess.run([str(directory/'test')], timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
