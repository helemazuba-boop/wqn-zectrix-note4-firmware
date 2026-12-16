#!/usr/bin/env python3
"""Exercise production WiFi role, retry and handoff paths with host ports; not HIL."""
from pathlib import Path
import argparse
import subprocess
import tempfile


def section(source, start, end):
    if source.count(start) != 1:
        raise ValueError(f'Production boundary changed: {start}')
    first = source.index(start)
    return source[first:source.index(end, first + len(start))]


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--station-source', type=Path, default=root/'main/wifi_manager.cpp')
    parser.add_argument('--station-header', type=Path, default=root/'main/wifi_manager.h')
    parser.add_argument('--station-only', action='store_true')
    args = parser.parse_args()
    service = (root/'main/services/connectivity_service.cpp').read_text()
    header = (root/'main/services/connectivity_service.h').read_text()
    storage = (root/'main/storage.cpp').read_text()
    store_header = (root/'main/storage.h').read_text()
    provision = (root/'main/provision_manager.cpp').read_text()
    definitions = ('namespace wqn::services {\n' + section(header, 'enum class ConnectivityState',
                    'struct ConnectivityDemandTicket') + section(header, 'enum class WifiNetworkRole', 'class ConnectivityDemand') + '}\nnamespace wqn {\n' +
                   section(store_header, 'struct WifiCredentialSlot', '// Outcome of MigrateLegacy') +
                   section(storage, 'void CopyWifiCredentialField(', '\nwqn::WifiCredentialStore EmptyWifiCredentialStore()') + '}\n')
    constants = section(service, 'constexpr char kTag[]', '\nStaticQueue_t g_command_queue_storage;')
    storage_paths = '\n'.join(section(storage, start, end) for start, end in (
        ('esp_err_t UpsertWifiCredential(', '\nesp_err_t SetWifiCredentialForRole('),
        ('esp_err_t SetWifiCredentialForRole(', '\nesp_err_t LoadWifiCredentials('),
    ))
    functions = '\n'.join(section(service, start, end) for start, end in (
        ('bool HasPendingUserConnection()', '// [wifi-redundancy] Publishes'),
        ('void PublishSnapshotIdentity()', '// [wifi-redundancy] Reloads'),
        ('void ReloadCredStoreFromNvs()', '// [wifi-redundancy] Retry'),
        ('void RetryLegacyWifiMigrationIfNeeded()', '// [wifi-redundancy] Starts'),
        ('esp_err_t KickConnectFromStore()', '// [wifi-redundancy] Switches'),
        ('bool TryPivotToBackupSlot()', '\nbool PostAsyncCommand('),
        ('void ClearScheduledAction()\n{', '\nvoid ScheduleAction('),
        ('void ScheduleAction(ScheduledAction action, int64_t delay_us)\n{', '\nint64_t RetryDelayUs('),
        ('int64_t RetryDelayUs(', '\nesp_err_t BeginConnectionAttempt()\n{'),
        ('esp_err_t BeginConnectionAttempt()\n{', '\nvoid ScheduleBackoff(wqn::services::ConnectivityWaitResult failure)\n{'),
        ('void ScheduleBackoff(wqn::services::ConnectivityWaitResult failure)\n{', '\nvoid ResetBackoffEscalation()'),
        ('void ResetBackoffEscalation()', '\nvoid RecordAttemptFailure('),
        ('void RecordAttemptFailure(', '\nesp_err_t BeginProvisioning()'),
        ('esp_err_t StopRadioAndSetOff(', '\nesp_err_t StartConfiguredConnectivity('),
        ('void HandleDemandPolicyChanged()', '\nesp_err_t StartWithCredentials('),
        ('esp_err_t StartWithCredentials(', '\nesp_err_t PrepareForSleep('),
        ('esp_err_t HandleCommand(', '\nvoid HandleScheduledAction()'),
    ))
    # StartWithCredentials's extraction includes SwitchStoredNetwork as well.
    public_api = section(service, 'esp_err_t ConfigureStorageRecoveryConnectivityOnOwner()', '\nvoid SetConnectivityProvisioning()')
    report = section(provision, 'void ReportProvisioningConnectionResult(', '\n}  // namespace wqn')
    fixture = (root/'scripts/testdata/wifi_connectivity.cpp').read_text()
    for key, value in {'@@DEFINITIONS@@':definitions, '@@CONSTANTS@@':constants,
                       '@@POLICY@@':section(service, 'struct DemandPolicySnapshot {', '\nportMUX_TYPE g_demand_lock') +
                           section(service, 'bool GenerationAfter(', '\nuint32_t NextPolicyGenerationLocked('),
                       '@@STORAGE@@':storage_paths, '@@REPORT@@':report, '@@FUNCTIONS@@':functions,
                       '@@PUBLIC_API@@':public_api}.items():
        assert fixture.count(key) == 1, key
        fixture = fixture.replace(key, value)
    with tempfile.TemporaryDirectory(prefix='wqn-wifi-host-') as temporary:
        station = args.station_source.read_text()
        signature = next(line for line in args.station_header.read_text().splitlines()
                         if line.startswith('esp_err_t StartWifiWithCredentials('))
        handlers = section(station, 'esp_err_t RegisterHandlers()', '\n#endif')
        driver_fixture = (root/'scripts/testdata/wifi_station.cpp').read_text().replace(
            '@@STATION@@', section(station, 'esp_err_t StartWifiWithCredentials(',
                                    '\nesp_err_t StartWifiStationIfEnabled()')).replace(
            '@@SIGNATURE@@', signature).replace('@@HANDLERS@@', handlers)
        driver_fixture = ('#define WQN_TEST_MEMORY_ONLY '+str(int('memory_only' in signature))+'\n')+driver_fixture
        units = [('station', driver_fixture)] if args.station_only else [('connectivity', fixture), ('station', driver_fixture)]
        for name, unit in units:
            binary = Path(temporary)/name
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                            '-fno-sanitize-recover=all', '-x', 'c++', '-', '-o', str(binary)],
                           input=unit, text=True, check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    main()
