#!/usr/bin/env python3
"""Exercise actual startup/OTA confirmation with SDK metadata and hardware ports."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile
from test_audio_runtime import function
from test_sync_retry import section

MUTATIONS = ('early-confirm', 'ignore-health', 'mark-nonpending', 'skip-readback',
             'skip-selected-slot', 'restart-on-confirm-failure', 'skip-lease', 'skip-restart-health')


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=root/'main/main.cpp')
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    boot = args.source.read_text()

    def replace(old, new):
        nonlocal boot
        if boot.count(old) != 1:
            raise ValueError('OTA mutation boundary drift: '+old)
        boot = boot.replace(old, new, 1)

    if args.mutation == 'early-confirm':
        replace('    ESP_ERROR_CHECK(ConfirmRunningApp(contract_ok));\n', '')
        replace('    ESP_ERROR_CHECK(wqn::InitAiSession());',
                '    ESP_ERROR_CHECK(ConfirmRunningApp(contract_ok));\n    ESP_ERROR_CHECK(wqn::InitAiSession());')
    elif args.mutation == 'ignore-health':
        replace('ConfirmRunningApp(contract_ok)', 'ConfirmRunningApp(true)')
    elif args.mutation == 'mark-nonpending':
        replace('if (before.state != ESP_OTA_IMG_NEW && before.state != ESP_OTA_IMG_PENDING_VERIFY)', 'if (false)')
    elif args.mutation == 'skip-readback':
        start = boot.index('    result = wqn::runtime::ReadOtaBootState(&after);')
        end = boot.index('    ESP_LOGI(kTag, "running app marked valid', start)
        boot = boot[:start]+boot[end:]
    elif args.mutation == 'skip-selected-slot':
        replace('if (before.selected == nullptr || before.running == nullptr ||\n        before.selected->address != before.running->address ||\n        before.selected_entry != before.running_entry)', 'if (false)')
    elif args.mutation == 'skip-restart-health':
        replace('restart_contract_ok\n            ? ConfirmRunningApp(restart_contract_ok)',
                '(restart_contract_ok || true)\n            ? ConfirmRunningApp(true)')
    elif args.mutation == 'restart-on-confirm-failure':
        replace('if (confirmation != ESP_OK)', 'if (confirmation != ESP_OK && false)')
    elif args.mutation == 'skip-lease':
        replace('    ESP_ERROR_CHECK(confirmation_lease ? ESP_OK : ESP_ERR_INVALID_STATE);', '')

    sync = (root/'main/services/sync_service.cpp').read_text()
    storage = (root/'main/storage.cpp').read_text()
    fixture = (root/'scripts/testdata/sync_boot_recovery.cpp').read_text()
    fixture = fixture[:fixture.index('int main() {')]
    preamble, tests = (root/'scripts/testdata/ota_startup.cpp').read_text().split('@@TESTS@@')
    api = (root/'main/runtime/ota_boot_state.h').read_text()
    preamble = preamble.replace('@@OTA_STATE_API@@',api[api.index('namespace wqn::runtime {'):])
    signature = 'esp_err_t ConfirmRunningApp(' if 'esp_err_t ConfirmRunningApp(' in boot else 'void ConfirmRunningApp('
    old = 'int ConfirmRunningApp(bool) { calls.push_back("confirm-app"); return ESP_OK; }'
    assert fixture.count(old) == 1
    fixture = fixture.replace(old, preamble+'\n'+function(boot, signature), 1)
    assert fixture.count('bool RunContractFixtureSelfTest() { return true; }') == 1
    fixture = fixture.replace('bool RunContractFixtureSelfTest() { return true; }',
                              'bool RunContractFixtureSelfTest() { return contract_ok; }', 1)
    pure = function((root/'main/contract_fixtures.cpp').read_text(), 'bool RunStorageRestartContractSelfTest(')
    old = 'bool RunStorageRestartContractSelfTest() { return true; }'
    assert fixture.count(old)==1
    fixture = fixture.replace(old, 'bool CheckV3ControlContract(){return restart_contracts[0];}\n'
        'bool CheckWordStudyV1Contract(){return restart_contracts[1];}\n'
        'bool CheckProblemStudyV1Contract(){return restart_contracts[2];}\n'+pure)
    for name in ('audio', 'ai', 'agent', 'ui', 'power'):
        old = f'calls.push_back("{name}"); return ESP_OK;'
        assert fixture.count(old) == 1
        fixture = fixture.replace(old, f'calls.push_back("{name}"); return failed_service=="{name}" ? ESP_FAIL : ESP_OK;', 1)
    parts = {
        '@@RECOVERY@@': section(boot, '[[noreturn]] void EnterStorageRecoveryMode(', '\n}  // namespace'),
        '@@APP_MAIN@@': boot[boot.index('extern "C" void app_main(void)'):],
        '@@INIT_STORAGE@@': section(storage, 'esp_err_t InitStorage()', '\nbool ReadStorageCapacitySnapshot('),
        '@@PREPARE@@': section(sync, 'esp_err_t PrepareSyncServiceAtBoot()', '\n#if CONFIG_WQN_WIFI_STA_ENABLE\n\nbool EvaluateSyncWorkAtBoot()'),
        '@@START_SYNC@@': section(sync, 'esp_err_t StartSyncService()', '\n#endif  // CONFIG_WQN_WIFI_STA_ENABLE'),
    }
    for marker, value in parts.items():
        assert fixture.count(marker) == 1
        fixture = fixture.replace(marker, value, 1)
    fixture += tests
    compiler = shutil.which('g++')
    if not compiler:
        raise RuntimeError('g++ unavailable')
    failures = 0
    with tempfile.TemporaryDirectory(prefix='wqn-ota-startup-') as temporary:
        for wifi, agent in ((1, 1), (1, 0), (0, 0)):
            binary = Path(temporary)/f'wifi{wifi}-agent{agent}'
            subprocess.run([compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=undefined', '-fno-sanitize-recover=all', '-I', str(root/'main'),
                f'-DCONFIG_WQN_WIFI_STA_ENABLE={wifi}', f'-DCONFIG_WQN_AGENT_ENABLE={agent}',
                '-x', 'c++', '-', '-o', str(binary)], input=fixture, text=True, check=True, timeout=30)
            done = subprocess.run([str(binary)], timeout=10)
            if done.returncode not in (0, 1):
                raise RuntimeError('OTA startup fixture infrastructure failure')
            failures += done.returncode
    print(f'OTA startup: 3 configurations, {failures} failures (production startup; SDK/RTOS ports; NOT HIL)', flush=True)
    return 1 if failures else 0


if __name__ == '__main__':
    raise SystemExit(main())
