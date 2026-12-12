#!/usr/bin/env python3
"""Fault-model regression inventory used locally and by firmware CI. NOT HIL.

Negative controls must finish their assertions and reject the intended semantic
fault. Compiler errors, timeouts, sanitizer errors and Python exceptions fail
the gate; a nonzero exit alone never counts as a detected mutation.
"""
import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import re
import subprocess
import sys
import time


@dataclass(frozen=True)
class Case:
    name: str
    model: str
    group: str
    args: tuple
    rejection: str = ''
    completion: str = ''


def cases():
    result = []
    result.append(Case('startup-ignore-outbox-hold', 'R-08: definite unavailable outbox must block business startup',
                       'controls', ('test_sync_boot_recovery.py', '--mutation', 'ignore-outbox-hold'), r'^FAIL:',
                       r'Sync boot recovery: 3 configurations, [1-9]\d* failures'))
    for mutation in ('skip-interrupted', 'ignore-captured-sha', 'use-temporary-at-boot',
                     'scan-only-before-first-fault', 'ignore-damaged-observation-sha'):
        result.append(Case(f'journal-source-{mutation}', 'R-08: native source precedence and exact archived bytes',
                           'controls', ('test_recovery_journal.py', '--source', '--mutation', mutation),
                           r'^FAIL bounded-journal:', r'Recovery journal source: \d+ cases, \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_plan', 'R-08: verified export to device USB plan and fresh challenge',
                       'runtime', ('test_recovery_plan.py',)))
    result.append(Case('recovery-plan-stale-challenge', 'R-08: a prior USB frame cannot bind to a fresh verification request',
                       'controls', ('test_recovery_plan.py', '--mutation', 'ignore-challenge'), r'^FAIL recovery-plan ',
                       r'Recovery plan wire: \d+ checks, [1-9]\d* failures \(host USB ports; NOT HIL\)'))
    result.append(Case('recovery-plan-unpresented', 'R-08: failed panel presentation cannot authorize networking',
                       'controls', ('test_storage_recovery.py', '--part', 'ui', '--mutation', 'unpresented-plan'),
                       r'^FAIL recovery-ui:', r'Storage recovery UI: \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_verification', 'R-08: one read-only admitted original, cloud history and final source recheck round',
                       'runtime', ('test_recovery_verification.py',)))
    for mutation in ('duplicate-receipts', 'skip-source-recheck', 'ignore-receipt-time', 'ignore-retained-candidate',
                     'use-policy-version-as-ordering', 'allow-unconfirmed-candidate-acks', 'skip-candidate-spool-recheck',
                     'skip-batch-original-recheck', 'skip-batch-ack-coverage', 'skip-damaged-fingerprint-recheck',
                     'skip-install-archive-recheck', 'ignore-install-rollback-digest', 'ignore-receipt-observation-id'):
        result.append(Case(f'recovery-verification-{mutation}', 'R-08: unchanged source, unique receipts and exact semantic binding',
                           'controls', ('test_recovery_verification.py', '--mutation', mutation), r'^FAIL verification ',
                           r'Recovery verification: \d+ cases, \d+ checks, [1-9]\d* failures \(host ports; NOT HIL\)'))
    result.append(Case('logical_manifest_binding', 'R-08: device-computed logical export manifest and repeated source binding',
                       'runtime', ('test_evidence_transfer.py', '--logical-only')))
    result.append(Case('logical-manifest-skip-binding', 'R-08: USB commit ACK requires a device-matching logical manifest',
                       'controls', ('test_evidence_transfer.py', '--logical-only', '--mutation', 'skip-logical-manifest'),
                       r'^FAIL transfer: logical-',
                       r'Evidence transfer: \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_context_wire', 'R-08: bounded native SQL-origin context pages and receipt binding',
                       'runtime', ('test_recovery_context_wire.py',)))
    result.append(Case('recovery_history_client', 'R-08: one recovery HTTPS context round with source and pairing checks',
                       'runtime', ('test_recovery_receipts.py', '--history')))
    for mutation in ('history-skip-recheck', 'history-skip-candidates'):
        result.append(Case(f'recovery-{mutation}', 'R-08: complete pages and final pairing required',
                           'controls', ('test_recovery_receipts.py', '--history', '--mutation', mutation),
                           r'^FAIL recovery-history:',
                           r'Recovery history client total: \d+ scenarios, \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_word_traversal', 'R-08: full pinned universe/global duplicates/native segment order and immutable round bitmap before native replay',
                       'runtime', ('test_recovery_word_traversal.py',)))
    result.append(Case('recovery_source_recheck', 'R-08: streaming checks of admitted originals after networking',
                       'runtime', ('test_recovery_word_traversal.py', '--source-recheck')))
    for mutation in ('skip-recheck-digest','skip-recheck-primary','skip-recheck-interrupted-primary',
                     'skip-recheck-pack','skip-recheck-pack-reopen','skip-recheck-nvs'):
        result.append(Case(f'recovery-{mutation}', 'R-08: recheck includes selected and higher-priority copies, packs and NVS',
                           'controls', ('test_recovery_word_traversal.py', '--source-recheck', '--mutation', mutation),
                           r'^FAIL traversal-state:',
                           r'Recovery source recheck: \d+ cases, \d+ checks, [1-9]\d* failures'))
    for mutation in ('skip-total','wrong-start','skip-item-order','skip-global-duplicates','raw-word-case','skip-sort-index',
                     'skip-shuffle-rank','skip-bitmap','logical-itemset-order','skip-itemset-sha','skip-actor','skip-round',
                     'skip-generation','skip-progress','borrow-options','omit-round-primary','omit-universe-source-name',
                     'borrow-binding-budget','allow-binding-reentry','allocate-in-binding'):
        result.append(Case(f'word-traversal-{mutation}', 'R-08: native full-scope bitmap/rank/order/total and complete source identity cannot be bypassed',
                           'controls', ('test_recovery_word_traversal.py','--mutation',mutation),r'^FAIL traversal-state:',
                           r'Recovery word traversal: \d+ cases, \d+ checks, [1-9]\d* failures; frozen native sequence/WQEL, real source/replay, NVS/VFS ports; NOT HIL'))
    result.append(Case('recovery_eligibility_source', 'R-08: immutable native WQEL round, bounded canonical bytes/full identity and independent primary authority',
                       'runtime', ('test_recovery_eligibility_source.py',)))
    for mutation in ('ignore-round','allow-future','skip-crc','skip-canonical','unsupported-as-corrupt',
                     'allow-pin-alias','borrow-round-request','allocate-in-decoder'):
        result.append(Case(f'eligibility-source-{mutation}', 'R-08: latest cache, unsupported round material and short-token collisions cannot authorize immutable round admission',
                           'controls', ('test_recovery_eligibility_source.py','--mutation',mutation),r'^FAIL eligibility-source:',
                           r'Recovery eligibility source: \d+ cases, \d+ checks, [1-9]\d* failures; frozen WQEL producer/SDK CRC, explicit VFS ports; NOT HIL'))
    result.append(Case('descriptor_family_preservation', 'R-08: ordinary descriptor primary authority, full-SID family GC/pin preservation and legitimate backup recovery',
                       'runtime', ('test_descriptor_family_preservation.py',)))
    for mutation in ('io-fallback','unknown-header-backup','format-as-corrupt','payload-as-corrupt','oversize-as-corrupt',
                     'ignore-eof','ignore-active-token','ignore-outbox-token','ignore-slot-token'):
        result.append(Case(f'descriptor-family-{mutation}', 'R-08: unknown primary/header/EOF and shortened filename collisions cannot authorize backup or destructive family cleanup',
                           'controls', ('test_descriptor_family_preservation.py','--mutation',mutation),r'^FAIL: family ',
                           r'Descriptor family assertions: \d+ complete; real POSIX \+ production store \+ SDK CRC; NOT HIL\n\d+ PASS / [1-9]\d* FAIL \(real descriptor codec/files/seam; NOT HIL\)\nDescriptor family preservation complete; full production store/real POSIX/SDK CRC; NOT HIL'))
    result.append(Case('recovery_descriptor_source', 'R-08: actual native descriptor payload, full SID, bounded owner and independent backup admission',
                       'runtime', ('test_recovery_descriptor_source.py',)))
    for mutation in ('ignore-full-sid','ignore-header-sid','allow-future','payload-as-corrupt','ignore-semantics',
                     'allow-unsupported-backup','ignore-hash','ignore-close','borrow-budget','borrow-descriptor-request','allocate-in-descriptor'):
        result.append(Case(f'descriptor-source-{mutation}', 'R-08: CRC-valid unsupported shapes and SID collisions cannot authorize an old descriptor backup',
                           'controls', ('test_recovery_descriptor_source.py','--mutation',mutation),r'^FAIL descriptor-source:',
                           r'Recovery descriptor source: \d+ cases, \d+ checks, [1-9]\d* failures; frozen native producer/SDK CRC, VFS ports; NOT HIL'))
    result.append(Case('recovery_local_state', 'R-08: original rolling window/immutable descriptor/facts/real pinned pack/native replay/NVS local consistency',
                       'runtime', ('test_recovery_local_state.py',)))
    for mutation in ('skip-original-policy','ignore-config','ignore-window','ignore-cursor','ignore-has-more',
                     'relative-position','double-start-index','omit-descriptor-primary','borrow-pin','skip-descriptor-binding',
                     'binding-borrow-budget','binding-allow-reentry','allocate-in-binding','skip-covered-membership','skip-pin-tail'):
        result.append(Case(f'local-state-{mutation}', 'R-08: original source and all matching facts require exact descriptor binding without rewriting accepted identity',
                           'controls', ('test_recovery_local_state.py','--mutation',mutation),r'^FAIL local-state:',
                           r'Recovery local state: \d+ cases, \d+ checks, [1-9]\d* failures; production descriptor/source/content/replay, NVS/VFS ports; NOT HIL'))
    result.append(Case('recovery_content_state', 'R-08: actual original source/journal/pinned content membership before replay, all retained facts and post-content NVS checks',
                       'runtime', ('test_recovery_content_state.py',)))
    for mutation in ('skip-content-binding','omit-content-name','omit-candidates','only-current-partitions',
                     'skip-covered-facts','allow-uuid-alias','ignore-candidate-scope','allow-cross-pack-duplicates',
                     'ignore-missing-reference','borrow-request','borrow-budget','allow-reentry','allocate-in-binding',
                     'binding-borrow-budget','binding-allow-reentry'):
        result.append(Case(f'content-state-{mutation}', 'R-08: no candidate/covered fact/alias/ambiguous scope or source identity may bypass actual content binding',
                           'controls', ('test_recovery_content_state.py','--mutation',mutation),r'^FAIL (?:content|native)-state:',
                           r'Recovery content state: \d+ cases, \d+ checks, [1-9]\d* failures; production source/policy/pack/replay, NVS/VFS ports; NOT HIL'))
    result.append(Case('recovery_pack_source', 'R-08: actual read-only managed pack files, complete SHA, bounded native members, every allocation/hash fault and original-byte retention',
                       'runtime', ('test_recovery_pack_source.py',)))
    for mutation in ('prefix-shadows-valid','skip-final-hash','ignore-close','skip-count','skip-lexemes',
                     'skip-utf8','skip-duplicate-ids','borrow-request','borrow-budget','allow-reentry',
                     'readwrite','ignore-pack-lease','allocate-in-reader'):
        result.append(Case(f'pack-source-{mutation}', 'R-08: full hashes and all rows are required; resource, ownership, lease and identity failures preserve existing output',
                           'controls', ('test_recovery_pack_source.py','--mutation',mutation),r'^FAIL pack-source:',
                           r'Recovery pack source total: \d+ cases, \d+ checks, [1-9]\d* failures; real POSIX/production reader/SDK cJSON; NOT HIL'))
    result.append(Case('recovery_material_policy', 'R-08: complete retained observation history, source/fact policy, hidden lifecycle conflicts and preserved wide native codecs',
                       'runtime', ('test_recovery_material_policy.py',)))
    for mutation in ('skip-source-policy','allow-unsafe-counter','allow-duplicate-items','skip-time',
                     'skip-request-conflict','skip-sequence-conflict','only-current-partitions','skip-membership',
                     'skip-checkpoint','allow-case-alias','borrow-budget','ignore-deadline','allocate-in-policy'):
        result.append(Case(f'material-policy-{mutation}', 'R-08: all original observation history and exact native source bindings must pass bounded repair policy',
                           'controls', ('test_recovery_material_policy.py','--mutation',mutation),r'^FAIL native-state:',
                           r'Recovery material policy: \d+ cases, \d+ checks, [1-9]\d* failures; actual policy/native producers/SDK CRC; NOT HIL'))
    result.append(Case('native-state-skip-material-policy', 'R-08: owner source assembly actually invokes material policy before replay or publication',
                       'controls', ('test_recovery_native_state.py','--mutation','skip-material-policy'),r'^FAIL native-state:',
                       r'Recovery native state: \d+ cases, \d+ checks, [1-9]\d* failures; production source/context/replay, NVS/VFS ports; NOT HIL'))
    result.append(Case('recovery_domain_context', 'R-08: actual SDK NVS default scope, full generation, pending marker and pairing hash without writes or credential disclosure',
                       'runtime', ('test_recovery_domain_context.py',)))
    for mutation in ('readwrite','prefix-only','erase-secret-wipe','ignore-pack-lease','token-error-as-absence',
                     'truncate-generation','allocate-in-reader','allocate-nothrow-in-reader'):
        result.append(Case(f'domain-context-{mutation}', 'R-08: typed observations preserve hidden bytes, errors, full generations, secret wiping and standard allocation observation',
                           'controls', ('test_recovery_domain_context.py','--mutation',mutation),r'^FAIL domain-context:',
                           r'Recovery domain context total: \d+ cases, \d+ checks, [1-9]\d* failures; actual SDK NVS/read-only/token wipe; NOT HIL'))
    result.append(Case('recovery_native_state', 'R-08: actual pinned session and complete journal, derived Word context, native replay then pause overlay and NVS recheck',
                       'runtime', ('test_recovery_native_state.py',)))
    for mutation in ('skip-overlay','skip-recheck','omit-primary-fingerprint','borrow-request','borrow-budget',
                     'allow-reentry','ignore-pairing','ignore-context-complete','allocate-in-state'):
        result.append(Case(f'native-state-{mutation}', 'R-08: joint read preserves prior owners and requires complete immutable source/context binding before publication',
                           'controls', ('test_recovery_native_state.py','--mutation',mutation),r'^FAIL native-state:',
                           r'Recovery native state: \d+ cases, \d+ checks, [1-9]\d* failures; production source/context/replay, NVS/VFS ports; NOT HIL'))
    result.append(Case('recovery_journal', 'R-08: checked bounded journal partitions and native replay parity with full profile capacity',
                       'runtime', ('test_recovery_journal.py',)))
    for mutation in ('ignore-crc','keep-ack-pending','lose-suspend-reason','ignore-word-coverage',
                     'ignore-note-pins','normalize-hidden-bytes','ignore-replay-deadline','borrow-replay-budget','reject-native-ack-metadata'):
        result.append(Case(f'recovery-journal-{mutation}', 'R-08: native journal/replay must preserve raw facts, cursor, pins and cooperative budget',
                           'controls', ('test_recovery_journal.py','--mutation',mutation),r'^FAIL bounded-journal:',
                           r'Recovery bounded journal: \d+ cases, \d+ checks, [1-9]\d* failures; frozen native oracle/SDK; NOT HIL'))
    result.append(Case('recovery_journal_source', 'R-08: actual read-only owner journal source, complete SHA, primary precedence and failure preservation',
                       'runtime', ('test_recovery_journal.py','--source')))
    for mutation in ('ignore-source-pin','allow-io-backup','borrow-source-request','borrow-source-budget',
                     'ignore-close','allow-future-backup','ignore-owner','allow-source-reentry','allow-capacity-backup',
                     'ignore-suspended-capacity'):
        result.append(Case(f'journal-source-{mutation}', 'R-08: caller, I/O, future format, source identity and owner failures cannot admit a backup or publish',
                           'controls', ('test_recovery_journal.py','--source','--mutation',mutation),r'^FAIL bounded-journal:',
                           r'Recovery journal source: \d+ cases, \d+ checks, [1-9]\d* failures; production reader/SDK; NOT HIL'))
    for name,args,completion in (
        ('journal-standard-allocation-observer',(),r'Recovery bounded journal: \d+ cases, \d+ checks, [1-9]\d* failures'),
        ('journal-source-standard-allocation-observer',('--source',),r'Recovery journal source: \d+ cases, \d+ checks, [1-9]\d* failures')):
        result.append(Case(name, 'R-08: actual standard allocation observation must include native scanning and owner source calls',
                           'controls', ('test_recovery_journal.py',*args,'--mutation','allocate-in-scanner'),r'^FAIL bounded-journal:',completion))
    result.append(Case('bounded_session_codec_parity', 'R-08: frozen d56e782 native wire producer/parser against current bounded source, including every truncated payload',
                       'runtime', ('test_bounded_session_codec_parity.py',)))
    result.append(Case('recovery_session_source', 'R-08: bounded native Word/Note source bytes, checked PSRAM, zero C++ allocations, SHA pin and independent primary precedence',
                       'runtime', ('test_recovery_session_source.py',)))
    for mutation in ('ignore-hash','ignore-size','allow-stale-backup','ignore-close','io-as-corrupt','borrow-request','borrow-budget','allow-future','ignore-canonical','allocate-in-decoder'):
        result.append(Case(f'session-source-{mutation}', 'R-08: reject altered source identity, stale backup, I/O ambiguity and borrowed caller state',
                           'controls', ('test_recovery_session_source.py','--mutation',mutation),r'^FAIL session-source:',
                           r'Recovery session source: \d+ cases, \d+ checks, [1-9]\d* failures; production/SDK; NOT HIL'))
    result.append(Case('session_read_preservation', 'N-07/R-08: production Word/Note readers, backup writes and checkpoint/compaction scheduling preserve originals on I/O',
                       'runtime', ('test_session_read_preservation.py',)))
    for mutation in ('allow-io-fallback','ignore-read-error','ignore-close-error','ignore-unknown-short','drop-backup-error'):
        result.append(Case(f'session-read-{mutation}', 'N-07: I/O classification, strict EOF/close and backup error propagation gate every recovery write',
                           'controls', ('test_session_read_preservation.py','--mutation',mutation),r'^FAIL session-read:',
                           r'Session read preservation total: \d+ scenarios, \d+ checks, [1-9]\d* failures; production/SDK; NOT HIL'))
    result.append(Case('recovery_word_context', 'R-08: actual SDK NVS, retained cursor CRC/layout, exact scope generation and stale-NVS legacy precedence',
                       'runtime', ('test_recovery_word_context.py',)))
    for mutation in ('ignore-scope','ignore-marker','stale-fallback','ignore-mount','borrow-binding','borrow-budget',
                     'skip-legacy-eof','ignore-cursor-crc','readwrite-open'):
        result.append(Case(f'word-context-{mutation}', 'R-08: incomplete, misbound, mutable or writing context reads cannot authorize a pause/generation observation',
                           'controls', ('test_recovery_word_context.py','--mutation',mutation),r'^FAIL word-context:',
                           r'Recovery Word context total: \d+ cases, \d+ checks, [1-9]\d* failures; production/SDK; NOT HIL'))
    result.append(Case('recovery_candidate_stage', 'R-08: candidate verification and interrupted publication or rollback through the storage owner',
                       'runtime', ('test_recovery_candidate_stage.py',)))
    for mutation in ('ignore-readback-digest', 'ignore-capacity', 'ignore-repair-hold', 'skip-install-readback',
                     'skip-install-ack-match', 'skip-target-readback', 'ignore-candidate-journal-prefix',
                     'ignore-candidate-terminal-conflicts', 'skip-checkpoint-projection',
                     'ignore-manifest-file-pins', 'ignore-proof-request-order', 'ignore-relocated-source-pins',
                     'ignore-reconstructed-copy-pin', 'ignore-reconstructed-location'):
        result.append(Case(f'candidate-stage-{mutation}', 'R-08: bounded capacity, exact source prefix, complete readback and candidate replay required',
                           'controls', ('test_recovery_candidate_stage.py', '--mutation', mutation),
                           r'^FAIL candidate-stage', r'Recovery candidate staging: \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_candidate_receiver', 'R-08: fragmented candidate bytes, role ordering, device session pins, complete SHA transcript and discardable staging',
                       'runtime', ('test_recovery_candidate.py',)))
    for mutation in ('ignore-nonce','skip-file-hash','skip-transcript','seal-early','allow-extra'):
        result.append(Case(f'candidate-receive-{mutation}', 'R-08: no stale, corrupt, truncated or trailing candidate input can seal staging',
                           'controls', ('test_recovery_candidate.py','--mutation',mutation),r'^FAIL candidate-receive:',
                           r'Recovery candidate receiver: \d+ checks, [1-9]\d* failures \(production decoder, RAM sink; NOT HIL\)'))
    result.append(Case('recovery_nvs_guard', 'R-08: actual SDK PHY calibration fallback must not open recovery NVS for writing outside storage owner',
                       'runtime', ('test_recovery_nvs_guard.py',)))
    for mutation in ('no-open-wrap','no-partition-wrap','allow-recovery-writes'):
        result.append(Case(f'recovery-nvs-{mutation}', 'R-08: linker boundaries must refuse both ordinary and partition-specific SDK readwrite opens',
                           'controls', ('test_recovery_nvs_guard.py','--mutation',mutation),r'^FAIL recovery-NVS:',
                           r'Recovery NVS guard total: \d+ cases, \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_receipt_sdk', 'R-08: installed SDK/parser prefetch and pending-status callback match production maintenance consumers',
                       'runtime', ('test_recovery_receipt_sdk.py',)))
    for mutation in ('skip-drain','reject-pending-status'):
        result.append(Case(f'receipt-sdk-{mutation}', 'R-08: SDK completion/prefetch and header callback status cannot be approximated away',
                           'controls', ('test_recovery_receipt_sdk.py','--mutation',mutation),r'^FAIL receipt-SDK:',
                           r'Recovery receipt SDK boundary: \d+ checks, [1-9]\d* failures'))
    result.append(Case('outbox_receipt_codec', 'R-08: source-pinned receipt identity, strict JSON and all SDK cJSON allocation failures',
                       'runtime', ('test_outbox_receipt_codec.py',)))
    for mutation in ('ignore-correlation','ignore-actor','ignore-order','allow-authority','allow-loose-json'):
        result.append(Case(f'receipt-codec-{mutation}', 'R-08: no partial, misbound or authority-bearing response may become repair evidence',
                           'controls', ('test_outbox_receipt_codec.py','--mutation',mutation),r'^FAIL receipt-codec:',
                           r'Outbox receipt codecs: \d+ checks, [1-9]\d* failures;'))
    result.append(Case('recovery_receipt_client', 'R-08: dedicated TLS client, immutable query, source ACK, prefetch drain, finite budget and preserved credentials',
                       'runtime', ('test_recovery_receipts.py',)))
    for mutation in ('skip-source','allow-redirects','skip-completion','skip-drain','skip-tls-time'):
        result.append(Case(f'receipt-client-{mutation}', 'R-08: transport provenance, complete bytes, TLS and calibrated time are mandatory',
                           'controls', ('test_recovery_receipts.py','--mutation',mutation),r'^FAIL recovery-receipt:',
                           r'Recovery receipt client total: \d+ scenarios, \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery_wifi_connectivity', 'R-08: maintenance WiFi retains partial initialization, uses RAM policy and avoids credentials/sync mutation',
                       'runtime', ('test_wifi_connectivity.py',)))
    result.append(Case('recovery_network_credentials', 'R-08: actual SDK NVS and production boot/owner admission permit only bounded read-only recovery credentials',
                       'runtime', ('test_recovery_network_credentials.py',)))
    for mutation in ('readwrite-open', 'ignore-invalid-blob', 'ignore-boot-policy', 'drop-token-validation'):
        result.append(Case(f'recovery-network-{mutation}', 'R-08: typed media, boot policy, credential validation and read-only NVS must fail closed',
                           'controls', ('test_recovery_network_credentials.py', '--mutation', mutation), r'^FAIL typed-nvs:',
                           r'Recovery network credentials total: \d+ cases, \d+ checks, [1-9]\d* failures; NOT HIL'))
    result.append(Case('note_contract_fixtures', 'Mirrored Note fixtures: pinned schema definitions and actual request/response codecs; explicit compatibility',
                       'runtime', ('test_note_contract_fixtures.py',)))
    for mutation in ('allow-unsafe-sequence', 'drop-session-items', 'ignore-correlation'):
        result.append(Case(f'note-fixture-{mutation}', 'Note fixture consumers must retain counters, items and request correlation',
                           'controls', ('test_note_contract_fixtures.py', '--mutation', mutation), r'^FAIL note-fixture:',
                           r'Note native fixtures: \d+ checks, [1-9]\d* failures \(production codecs, SDK cJSON; NOT HIL\)'))
    for mutation in ('drop-empty-ack', 'drop-empty-text'):
        result.append(Case(f'agent-fixture-{mutation}', 'Mirrored Agent streams retain absent-data acknowledgements and empty round delimiters',
                           'controls', ('test_agent_run_progress.py', '--mutation', mutation), r'^FAIL ',
                           r'Agent stream/client: \d+ checks, [1-9]\d* failures; \d+ builder allocation sites \(virtual HTTP/time; NOT HIL\)'))
    for mutation in ('short-default-budget', 'short-agent-budget'):
        result.append(Case(f'voice-budget-{mutation}', '60 s voice: actual default and Agent caller budgets retain late ASR, bounded silence and cancellation',
                           'controls', ('test_agent_voice_finalize.py', '--mutation', mutation), r'^FAIL ',
                           r'\d+ checks, [1-9]\d* failures \(real voice pipe \+ terminal ledger; virtual 100 Hz RTOS; NOT HIL\)'))
    result.append(Case('std-short-duration-cap', '60 s voice: actual STD clamp must retain duration on WS and HTTP fallback',
                       'controls', ('test_std_ai.py', '--mutation', 'short-duration-cap'), r'^FAIL std-session:',
                       r'STD production session: \d+ checks, [1-9]\d* failures \(production duration/owner; host ports; NOT HIL\)'))
    result.append(Case('storage_restart_codecs', 'R-15: real in-memory protocol fixtures/codecs must pass the schema restart checkpoint',
                       'runtime', ('test_storage_restart_codecs.py',)))
    result.append(Case('storage_restart_codecs_ja', 'R-15: real startup codecs must pass with Japanese manifest scope',
                       'runtime', ('test_storage_restart_codecs.py', '--language', 'ja')))
    result.append(Case('restart-codecs-corrupt-fixture', 'R-15: invalid real fixture must make the actual health probe fail', 'controls',
                       ('test_storage_restart_codecs.py','--mutation','bad-bootstrap-device'), r'^fixture check failed:',
                       r'Storage restart codecs: 4 checks, [1-9]\d* failures \(production fixtures/codecs/row parser; SDK cJSON; NOT HIL\)'))
    result.append(Case('ota_boot_state', 'R-15: inspect running/selected metadata without hiding errors or stale same-slot records',
                       'runtime', ('test_ota_boot_state.py',)))
    for mutation in ('collapse-read-error','first-current-entry','skip-confirm-selection'):
        result.append(Case(f'ota-state-{mutation}', 'R-15: selected entry, unambiguous reads and local health must precede OTA validity writes',
                           'controls', ('test_ota_boot_state.py','--mutation',mutation), r'^FAIL OTA state:',
                           r'OTA boot state: \d+ checks, [1-9]\d* failures \(production inspector/confirmation; installed SDK CRC/select/getter; partition ports; NOT HIL\)'))
    result.append(Case('ota_startup', 'R-15: local startup health and completed-schema checkpoint precede pending confirmation',
                       'runtime', ('test_ota_startup.py',)))
    for mutation in ('early-confirm','ignore-health','mark-nonpending','skip-readback','skip-selected-slot',
                     'restart-on-confirm-failure','skip-lease','skip-restart-health'):
        result.append(Case(f'ota-startup-{mutation}', 'R-15: health, lease, selected-slot/readback and schema restart must fail closed',
                           'controls', ('test_ota_startup.py','--mutation',mutation), r'^FAIL:',
                           r'OTA startup: 3 configurations, [1-9]\d* failures \(production startup; SDK/RTOS ports; NOT HIL\)'))
    result.append(Case('word_upload_store', 'Word upload: full store/protocol/selection, ACK groups and local retry deadline',
                       'runtime', ('test_word_upload_store.py',)))
    for mutation in ('small-peek', 'oversized-ack', 'no-read-backoff'):
        result.append(Case(f'word-upload-store-{mutation}', 'Word upload: reject incompatible read/write limits and cursorless local retry',
                           'controls', ('test_word_upload_store.py', '--mutation', mutation), r'^FAIL upload-store:',
                           r'Word upload/store: \d+ checks, [1-9]\d* failures \(full production store/upload/protocol/retry; libc \+ worker/transport ports; NOT HIL\)'))
    result.append(Case('sdk_header_resume', 'Agent: installed SDK parser retains partial headers across temporary waiting',
                       'runtime', ('test_sdk_header_resume.py',)))
    result.append(Case('agent-no-header-wait', 'Agent: temporary header waiting cannot fail or resubmit accepted requests', 'controls',
                       ('test_agent_run_progress.py', '--mutation', 'no-header-wait'), r'^FAIL ',
                       r'Agent stream/client: \d+ checks, [1-9]\d* failures;'))
    result.append(Case('sdk_stream_poll', 'STD ASR: installed SDK read cannot widen a short poll in its data callback',
                       'runtime', ('test_sdk_stream_poll.py',)))
    result.append(Case('sdk-stream-full-read-budget', 'STD ASR: detect the post-terminal SDK fill-buffer stall', 'controls',
                       ('test_sdk_stream_poll.py', '--mutation', 'full-read-budget'), r'^FAIL sdk-poll:',
                       r'SDK stream poll: \d+ checks, [1-9]\d* failures \(installed SDK read \+ production helper; parser/TCP/clock ports; NOT HIL\)'))
    result.append(Case('std_stream', 'STD: bounded long SSE text continues through terminals and ordered tools',
                       'runtime', ('test_std_stream.py',)))
    for mutation in ('frozen-thinking', 'drop-answer-tail'):
        result.append(Case(f'std-stream-{mutation}', 'STD: detect frozen thinking previews and discarded long answer tails',
                           'controls', ('test_std_stream.py', '--mutation', mutation), r'^FAIL std-stream:',
                           r'STD production SSE/history: \d+ checks, [1-9]\d* failures'))
    result.append(Case('std_ai', 'STD: transcription error never becomes a send confirmation',
                       'runtime', ('test_std_ai.py',)))
    result.append(Case('std_gesture_handoff', 'STD: transcribing owns status-bar gestures and confirmation needs a fresh press',
                       'runtime', ('test_ui_agent.py', '--handoff-only')))
    for mutation in ('bypass-transcribing-modal', 'keep-transcribing-editor', 'lose-midlength-short'):
        result.append(Case(f'std-{mutation}', 'STD: editor routing and snapshot handoff cannot escape transcribing ownership',
                           'controls', ('test_ui_agent.py', '--handoff-only', '--mutation', mutation), r'^FAIL STD handoff:',
                           r'STD handoff: \d+ checks, [1-9]\d* failures \(production UI dispatch/snapshot; host ports; NOT HIL\)'))
    for name in ('learning_time', 'word_session_start', 'rtc_timekeep', 'time_retention'):
        result.append(Case(name, 'R-11: calibrated-time admission, provenance/epoch, existing fact preservation and RTC/timer producers',
                           'runtime', (f'test_{name}.py',)))
    for mutation in ('allow-build', 'skip-input', 'skip-epoch', 'fabricate-timestamp', 'hold-old-buffer', 'skip-note-start', 'hold-retry'):
        result.append(Case(f'learning-time-{mutation}', 'R-11: reject approximate time, missing admission, mixed epochs, fake timestamps and held accepted facts',
                           'controls', ('test_learning_time.py', '--mutation', mutation), r'^FAIL learning-time:',
                           r'Learning time: \d+ checks, [1-9]\d* failures \(production clock/input admission/pumps; host ports; NOT HIL\)'))
    result.append(Case('word-session-clock-bypass', 'R-11: automatic offline continuation cannot bypass time admission', 'controls',
                       ('test_word_session_start.py', '--mutation', 'skip-clock-gate'), r'^FAIL: uncalibrated clock',
                       r'\d+ PASS / [1-9]\d* FAIL \(production start/chain/batch/pump, host cloud/card/I/O seams; NOT HIL\)'))
    for name, model, args in (
        ('word_offline_dispatch', 'Offline words: cached controls do not acquire radio demand', ()),
        ('protocol_request_oom', 'R-28/N-03/N-05: allocation failure and pinned wire contracts', ('--validate-schema',)),
        ('note_install_serialization', 'R-01: full/targeted installation interleavings', ()),
        ('manifest_load_preservation', 'R-06: I/O or memory failure preserves caches', ()),
        ('agent_voice_finalize', 'R-22: matching transport terminal during finalize', ()),
        ('stream_transport', 'R-12/R-23: bounded HTTP/control/SSE and interrupted reads', ('--validate-pages',)),
        ('flash_frame_assembly', 'R-29: rejected oversized frames cannot resume through later fragments', ()),
        ('agent_run_progress', 'R-30: submitted run stalls without first event', ()),
        ('pcm_preroll', 'R-26: tap/start commit order and rejected queues', ()),
        ('ai_force_full', 'R-32: full-refresh intent survives dispatch/defer/reject', ()),
        ('v3_sync_response', 'R-31: UUID/maxItems and transactional output', ()),
        ('problem_request_contract', 'N-01: strict complete Problem requests', ()),
        ('json_string_boundaries', 'N-04/N-06: external NUL and Unicode identity', ()),
        ('pack_json_boundaries', 'N-06: complete persisted pack text', ()),
        ('note_index_delivery', 'N-02: delayed results across full/targeted lanes', ()),
        ('sync_boot_recovery', 'R-08/R-18: pre-NVS preservation and normal recovery/startup ordering across WiFi/Agent profiles', ()),
        ('storage_schema', 'R-08/R-18: repair hold, explicit reset intent, stale consent and boot replay', ()),
        ('storage_mount_guard', 'R-18: ambiguous SPIFFS registration errors require actual mount proof', ()),
        ('outbox_forensics', 'R-08 ongoing: offline raw preservation and native journal/SDK CRC parity', ()),
        ('outbox_reconcile', 'R-08 ongoing: pinned raw evidence, authenticated receipts and non-authorizing review plans', ()),
        ('outbox_checkpoint', 'R-08 ongoing: native codec parity and local candidate checkpoint validation', ()),
        ('outbox_candidate', 'R-08: native combined replay, append-only candidates and independent verification', ('--scope','intact')),
        ('problem_outbox_recovery', 'R-09: actual SDK JSON/CRC, read proof and durable raw preservation before lossy repair', ()),
        ('problem_empty_cache', 'Problem owner query cache and preservation failure propagation through libc transactions', ()),
        ('storage_maintenance', 'R-08 ongoing: owner-only raw NVS evidence and no stale cursor fallback', ()),
        ('nvs_typed_presence', 'R-08/R-18: actual SDK typed presence, boot markers, cursor writes and supported volume formats', ()),
        ('nvs_pause_pipeline', 'R-08: actual SDK cursor errors and scope readiness reach the production pause/session loaders', ()),
        ('storage_evidence_capture', 'R-08 ongoing: frozen owner raw files/NVS, pinned stream receive and independent replay', ()),
        ('evidence_transfer', 'R-08 ongoing: physical consent, bounded USB transport, durable ACK and loss/corruption recovery', ()),
        ('raw_flash_import', 'R-08: pinned raw image to read-only SDK SPIFFS, original facts, receipt bridge and replay verification', ()),
        ('nvs_context', 'R-08: actual SDK read-only NVS, ambiguous source states, exact u64 and pinned original-image replay', ()),
        ('raw_flash_evidence', 'R-08 ongoing: unmounted main Flash, raw bytes, full-range recheck and independent replay', ()),
        ('word_cursor_guards', 'R-08 ongoing: pause source validation, migration and explicit read errors', ()),
        ('word_deck_scope_tail', 'R-08/R-18: preserve unknown scope metadata and replay only valid interrupted changes', ()),
        ('word_scope_autorepair', 'R-08: storage readiness and accepted manual/auto scope obligations', ()),
        ('word_local_descriptor', 'R-08: full native session/descriptor file preservation when scope is unresolved', ()),
        ('word_session_replay', 'R-08 ongoing: checkpoint replay and terminal cursor read failures', ()),
        ('pack_prune', 'R-08: unknown session pins preserve current and rollback packs', ()),
        ('sync_journal', 'N-06: opaque checkpoints and decode allocation faults', ()),
        ('sync_control', 'R-21: raw SEQUENCE_GAP, retry checkpoint and restart escalation', ()),
        ('sync_retry', 'R-21: bounded retries and independent outbox identities', ()),
        ('word_ack_upload', 'R-21: ACK batches, failures, yields and quiet maintenance', ()),
        ('agent_disabled', 'R-21: disabled Agent entry points refuse work', ()),
        ('display_recovery', 'R-10: cross-intent failure budget and recovery at 100/1000 Hz', ()),
        ('display_result_capacity', 'R-04: reserved queue capacity and receive-before-ACK at 100/1000 Hz', ()),
        ('ws_event_lifetime', 'R-25: client generations, pending callbacks and legal SDK stop ordering', ()),
    ):
        result.append(Case(name, model, 'runtime', (f'test_{name}.py', *args)))
    for name, model in (
        ('ws_release_deadline', 'R-24: missing release and stale request/generation'),
        ('storage_prepare_deadline', 'R-07: absolute deadline and detached owner lifetime'),
        ('storage_preservation_boot', 'R-08: physical boot hold, normal wake exclusion and fail-closed sampling'),
        ('storage_recovery', 'R-18: recovery model, owner delivery and UI confirmation'),
    ):
        for hz in (100, 1000):
            result.append(Case(f'{name}-{hz}', model, 'runtime',
                               (f'test_{name}.py', '--tick-hz', str(hz))))
    for part in ('facts', 'candidate'):
        result.append(Case(f'outbox_nvs_plan_{part}', 'R-08: source-bound NVS facts, pause precedence and complete native/CLI plan verification', 'runtime',
                           ('test_outbox_nvs_plan.py', '--part', part)))
    for name in ('word', 'note', 'problem', 'home', 'todo', 'settings', 'navigation', 'agent', 'display_submit', 'stack_gate'):
        result.append(Case(f'ui-{name}', f'R-21: UI {name} production behavior/gate fixtures', 'ui', (f'test_ui_{name}.py',)))
    result.append(Case('mount-guard-forget-mount-proof', 'R-18: an invalid-state error alone cannot prove storage is mounted', 'controls',
                       ('test_storage_mount_guard.py', '--mutation', 'forget-mount-proof'), r'^FAIL mount-guard:',
                       r'Storage mount guard: \d+ checks, [1-9]\d* failures \(production function; host SPIFFS API; NOT HIL\)'))
    for mutation in ('no-gap-escalation', 'forget-gap-session', 'drop-restored-attempt', 'retire-other-session'):
        result.append(Case(f'sync-{mutation}', 'R-21: escalation, restored attempts and session isolation', 'controls',
                           ('test_sync_control.py', '--mutation', mutation), r'^FAIL: GAP:', r'\d+ PASS / [1-9]\d* FAIL \(production control paths; NOT HIL\)'))
    for mutation in ('bypass-admission', 'early-ack', 'duplicate-terminal', 'short-queue'):
        result.append(Case(f'display-capacity-{mutation}', 'R-04: reservation/terminal/ACK proof assumptions', 'controls',
                           ('test_display_result_capacity.py', '--mutation', mutation), r'^FAIL capacity:',
                           r'Display result capacity: \d+ checks, [1-9]\d* failures'))
    for mutation in ('keep-backlog', 'ignore-client', 'ignore-generation', 'trust-raw-bits'):
        result.append(Case(f'ws-lifetime-{mutation}', 'R-25: retired payload, client identity, generation and wake-only semantics', 'controls',
                           ('test_ws_event_lifetime.py', '--mutation', mutation), r'^FAIL ',
                           r'WS event lifetime: \d+ checks, [1-9]\d* failures'))
    for mutation in ('short-hold', 'wake-select'):
        result.append(Case(f'preservation-boot-{mutation}', 'R-08: boot consent hold and deep-sleep exclusion', 'controls',
                           ('test_storage_preservation_boot.py', '--mutation', mutation), r'^FAIL preservation-boot:',
                           r'Preservation boot: \d+ checks, [1-9]\d* failures \(production selector; 1000 Hz; NOT HIL\)'))
    for mutation in ('late-preservation-gate', 'ignore-preservation-error'):
        result.append(Case(f'startup-{mutation}', 'R-08: boot preservation precedes schema/reset and sampling errors cannot resume startup', 'controls',
                           ('test_sync_boot_recovery.py', '--mutation', mutation), r'^FAIL:',
                           r'Sync boot recovery: 3 configurations, [1-9]\d* failures \(production startup; NOT HIL\)'))
    for mutation in ('short-hold', 'unpresented-reset', 'forget-uncertain', 'unconfirmed-export-digest'):
        result.append(Case(f'recovery-{mutation}', 'R-18: fresh held confirmation, presentation and uncertain writes', 'controls',
                           ('test_storage_recovery.py', '--part', 'model', '--mutation', mutation),
                           r'^FAIL recovery-model:', r'Storage recovery model: \d+ checks, [1-9]\d* failures'))
    result.append(Case('recovery-truncated-export-digest', 'R-08: show all saved manifest digest bytes', 'controls',
                       ('test_storage_recovery.py', '--part', 'ui', '--mutation', 'truncated-export-digest'),
                       r'^FAIL recovery-ui:', r'Storage recovery UI: \d+ checks, [1-9]\d* failures'))
    for mutation in ('wrong-crc', 'trust-analysis', 'legacy-word-capacity', 'ignore-descriptors'):
        result.append(Case(f'forensics-{mutation}', 'R-08 ongoing: CRC, profile capacity, descriptors and independently recomputed reports', 'controls',
                           ('test_outbox_forensics.py', '--mutation', mutation), r'^FAIL:',
                           r'Outbox forensics: \d+ scenarios, [1-9]\d* failures, 0 errors \(NOT HIL\)'))
    for mutation in ('trust-request-id', 'forget-suspension', 'trust-assessment', 'ignore-damaged-frame-conflicts'):
        result.append(Case(f'reconcile-{mutation}', 'R-08 ongoing: exact payload, suspend intent and derived evidence', 'controls',
                           ('test_outbox_reconcile.py', '--mutation', mutation), r'^FAIL reconcile:',
                           r'Outbox reconciliation: \d+ scenarios, [1-9]\d* failures, 0 errors \(NOT HIL\)'))
    for mutation in ('allow-window-mismatch', 'trust-legacy-nvs','allow-descriptor-unsupported-backup',
                     'ignore-descriptor-config','admit-descriptor-shuffle'):
        result.append(Case(f'checkpoint-{mutation}', 'R-08 ongoing: representable checkpoint and unverified NVS context', 'controls',
                           ('test_outbox_checkpoint.py', '--mutation', mutation), r'^FAIL checkpoint:',
                           r'Outbox checkpoint: \d+ scenarios, [1-9]\d* failures, 0 errors \(NOT HIL\)'))
    result.append(Case('outbox_damaged_candidate', 'R-08: reconstruct intact frames, keep unknown ranges and verify native Word/Note replay',
                       'runtime', ('test_outbox_candidate.py', '--scope', 'damaged')))
    for mutation in ('trust-candidate', 'normalize-unknown-session', 'skip-final-receipts', 'skip-final-plan-pin'):
        result.append(Case(f'native-candidate-{mutation}', 'R-08 ongoing: independent native recomputation and exact retained bytes', 'controls',
                           ('test_outbox_candidate.py', '--scope', 'intact', '--mutation', mutation), r'^FAIL native-candidate:',
                           r'Native outbox candidate: \d+ scenarios, [1-9]\d* failures, 0 errors \(NOT HIL\)'))
    result.append(Case('word_offline_dispatch-force-network', 'Offline words: reject network demand for cached controls', 'controls',
                       ('test_word_offline_dispatch.py', '--mutation', 'force-network'), r'^FAIL:',
                       r'Offline word dispatch: \d+ checks, [1-9]\d* failures \(NOT HIL\)'))
    result.append(Case('agent-wire-unbounded-budget', 'Agent: wire health remains bounded while business progress waits', 'controls',
                       ('test_agent_run_progress.py', '--mutation', 'wire-unbounded-budget'), r'^FAIL ',
                       r'Agent stream/client: \d+ checks, [1-9]\d* failures;'))
    for mutation in ('trust-ack', 'skip-ready', 'allow-manual-logical'):
        result.append(Case(f'evidence-transfer-{mutation}', 'R-08: READY and group ACK bind the capture and persisted bytes', 'controls',
                           ('test_evidence_transfer.py', '--mutation', mutation), r'^FAIL transfer:',
                           r'Evidence transfer: \d+ checks, [1-9]\d* failures \(production worker/transport/raw; host SDK ports; NOT HIL\)'))
    for mutation in ('ignore-encryption', 'ignore-table-digest', 'skip-replay', 'ignore-source-recheck'):
        result.append(Case(f'raw-import-{mutation}', 'R-08: encrypted/unrechecked source, partition integrity and original-image replay cannot be bypassed', 'controls',
                           ('test_raw_flash_import.py', '--mutation', mutation), r'^FAIL raw-import:',
                           r'Raw Flash import: \d+ checks, [1-9]\d* failures \(SDK RO/native raw/forensics; synthetic media; NOT HIL\)'))
    for mutation in ('ignore-flags', 'truncate-generation-policy', 'ignore-cursor-crc', 'ignore-session-binding', 'skip-replay'):
        result.append(Case(f'nvs-context-{mutation}', 'R-08: unknown NVS, high generation, cursor/session binding and original-image replay stay held', 'controls',
                           ('test_nvs_context.py', '--mutation', mutation), r'^FAIL nvs-context:',
                           r'NVS context: \d+ checks, [1-9]\d* failures \(actual SDK RO/CRC/raw import; synthetic media; NOT HIL\)'))
    for mutation in ('hide-wrong-type', 'ignore-disappearance', 'overwrite-cursor', 'hide-boot-intent', 'drop-legacy-volume', 'accept-embedded-nul'):
        result.append(Case(f'nvs-typed-{mutation}', 'R-08/R-18: existing wrong types, disappearance, boot intent and legacy formats cannot be hidden', 'controls',
                           ('test_nvs_typed_presence.py', '--mutation', mutation), r'^FAIL typed-nvs:',
                           r'NVS typed presence total: \d+ checks, [1-9]\d* failures \(actual SDK and production functions; host bridge; NOT HIL\)'))
    for mutation in ('swallow-layer-error', 'hide-reader-error', 'ignore-scope-readiness'):
        result.append(Case(f'nvs-pause-{mutation}', 'R-08: neither pause layer may swallow NVS errors or bypass unready scope', 'controls',
                           ('test_nvs_pause_pipeline.py', '--mutation', mutation), r'^FAIL typed-nvs:',
                           r'NVS pause pipeline total: 154 checks, [1-9]\d* failures \(actual SDK/readers/loader; healthy journal ports; NOT HIL\)'))
    for mutation in ('skip-replay', 'ignore-source-binding', 'drop-false', 'drop-native-overlay', 'drop-verify-context', 'ignore-output-boundary', 'pause-before-replay'):
        result.append(Case(f'nvs-plan-{mutation}', 'R-08: original-image replay, exact source binding, false/terminal pause and input isolation cannot be bypassed', 'controls',
                           ('test_outbox_nvs_plan.py', '--mutation', mutation), r'^FAIL nvs-plan:',
                           r'NVS plan context: 1 scenarios, [1-9]\d* failures, 0 errors \(actual SDK/raw/native; NOT HIL\)'))
    for mutation in ('ignore-consent', 'ignore-size', 'skip-recheck'):
        result.append(Case(f'raw-flash-{mutation}', 'R-08: sensitive scope, physical size and source reread cannot be bypassed', 'controls',
                           ('test_raw_flash_evidence.py', '--mutation', mutation), r'^FAIL raw-flash:',
                           r'Raw Flash evidence: \d+ scenarios, [1-9]\d* failures, 0 errors \(host SDK ports; NOT HIL\)'))
    result.append(Case('storage_maintenance_ja', 'R-08: read-only Japanese scope and cursor evidence',
                       'runtime', ('test_storage_maintenance.py', '--language', 'ja')))
    for mutation in ('ignore-nvs-size', 'truncate-size', 'write-open'):
        result.append(Case(f'maintenance-nvs-{mutation}', 'R-08: raw size, explicit presence and read-only evidence', 'controls',
                           ('test_storage_maintenance.py', '--mutation', mutation), r'^FAIL maintenance-nvs:',
                           r'Storage maintenance NVS: \d+ checks, [1-9]\d* failures \(host ports; NOT HIL\)'))
    for mutation in ('ignore-mode', 'skip-recheck', 'write-open', 'trust-transcript', 'omit-eligibility', 'allow-manual-logical', 'omit-problem'):
        result.append(Case(f'evidence-capture-{mutation}', 'R-08: maintenance admission, raw source recheck, read-only NVS and transcript integrity', 'controls',
                           ('test_storage_evidence_capture.py', '--mutation', mutation), r'^FAIL evidence:',
                           r'Storage evidence: \d+ scenarios, [1-9]\d* failures, 0 errors \(host ports; NOT HIL\)'))
    for mutation in ('bypass-preservation', 'skip-ack', 'ignore-read-proof', 'ignore-recheck', 'ignore-sync', 'overwrite-partial'):
        result.append(Case(f'problem-evidence-{mutation}', 'R-09: raw originals, ACK path, read proof, final byte comparison, fsync and exclusive stages', 'controls',
                           ('test_problem_outbox_recovery.py', '--mutation', f'evidence-{mutation}'), r'^FAIL: evidence:',
                           r'Problem evidence: \d+ checks, [1-9]\d* failures \(host only; NOT HIL\)'))
    result.append(Case('word-cursor-swallow-error', 'R-08: failed cursor cannot restore an unpaused session', 'controls',
                       ('test_word_session_replay.py', '--mutation', 'swallow-cursor-error'), r'^FAIL: cursor read failure',
                       r'\d+ PASS / [1-9]\d* FAIL \(host storage mocks; NOT power-loss or concurrency HIL\)'))
    for mutation in ('truncate-generation', 'erase-invalid-marker', 'accept-invalid-uuid', 'publish-unverified-cache',
                     'skip-prior-tail', 'reopen-after-failure'):
        result.append(Case(f'deck-scope-{mutation}', 'R-08/R-18: unknown scope evidence cannot authorize destructive replay', 'controls',
                           ('test_word_deck_scope_tail.py', '--mutation', mutation), r'^FAIL scope-recovery:',
                           r'Deck scope recovery: \d+ checks, [1-9]\d* failures \(host NVS ports; NOT HIL\)'))
    result.append(Case('word-ignore-scope-fence', 'R-08: unresolved scope cannot authorize journal/session/GC changes', 'controls',
                       ('test_word_session_replay.py', '--mutation', 'ignore-scope-fence'), r'^FAIL: unready scope',
                       r'\d+ PASS / [1-9]\d* FAIL \(host storage mocks; NOT power-loss or concurrency HIL\)'))
    for name, mutation, summary in (
        ('display_recovery', 'no-limit', 'Display recovery'),
        ('storage_prepare_deadline', 'double-budget', 'Storage preparation deadline'),
        ('ai_force_full', 'drop-update-force', 'AI force-full dispatch'),
        ('v3_sync_response', 'skip-uuid', 'V3 sync response'),
        ('note_index_delivery', 'accept-old-bulk', 'Note index delivery'),
    ):
        result.append(Case(f'{name}-{mutation}', f'{name}: reject removed semantic guard', 'controls',
                           (f'test_{name}.py', '--mutation', mutation), r'^FAIL ',
                           re.escape(summary) + r': \d+ checks, [1-9]\d* failures'))
    result.append(Case('json_string_boundaries-bad-hex', 'N-04/N-06: malformed Unicode guard', 'controls',
                       ('test_json_string_boundaries.py', '--mutation', 'bad-hex'), r'^FAIL ',
                       r'JSON string boundaries: \d+ protocol cases, \d+ checks, [1-9]\d* failures'))
    for mutation in ('ignore-invalid', 'strip-cr', 'ignore-record-limit', 'skip-ack-guard',
                     'skip-pending-sync', 'ignore-probe-close', 'truncate-confirm'):
        result.append(Case(f'problem-park-{mutation}', 'Problem park: strict bounded frames, upload admission and uncertain-write confirmation', 'controls',
                           ('test_problem_outbox_recovery.py', '--mutation', f'park-{mutation}'), r'^FAIL: park',
                           r'Problem park total: \d+ checks, [1-9]\d* failures \(real SDK/transactions/upload; NOT HIL\)'))
    result.append(Case('evidence-transfer-allow-nul', 'R-08: complete control lines must reject hidden NUL suffixes before READY or ACK admission', 'controls',
                       ('test_evidence_transfer.py', '--mutation', 'allow-nul'), r'^FAIL transfer: nul-',
                       r'Evidence transfer: \d+ checks, [1-9]\d* failures \(production worker/transport/raw; host SDK ports; NOT HIL\)'))
    result.append(Case('storage-control-lost-notify', 'Host controller: notifications before wait cannot consume the entire unchanged watchdog budget', 'controls',
                       ('test_storage_prepare_deadline.py', '--mutation', 'control-lost-notify'), r'^FAIL controller handles notification before wait',
                       r'Storage preparation deadline: \d+ checks, [1-9]\d* failures;'))
    return result


INFRA_FAILURE = re.compile(r'Traceback \(most recent call last\)|AddressSanitizer|LeakSanitizer|runtime error:|fatal error:|\berror:', re.I)


def accepted(case, returncode, output):
    if INFRA_FAILURE.search(output):
        return False
    if not case.rejection:
        return returncode == 0
    return (returncode == 1 and re.search(case.rejection, output, re.M) is not None and
            re.search(case.completion, output, re.M) is not None)


def selftest():
    control = Case('control', 'fixture', 'controls', (), r'^FAIL assertion', r'2 checks, 1 failures')
    good = 'FAIL assertion\n2 checks, 1 failures\n'
    for code, output, expected in (
        (1, good, True), (0, good, False), (1, 'FAIL: mutation boundary drift', False),
        (1, 'FAIL assertion\nTraceback (most recent call last)\n2 checks, 1 failures', False),
        (1, good + 'fatal error: missing header', False), (1, good + 'runtime error: UB', False),
        (-11, good, False), (2, good, False), (1, '2 checks, 1 failures', False),
        (1, good + 'ERROR: AddressSanitizer: failure', False),
    ):
        if accepted(control, code, output) != expected:
            raise SystemExit('FAIL: negative-control result classification')
    print('PASS: 10 runner failure-classification cases (NOT HIL)')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--group', choices=('runtime', 'ui', 'controls', 'all'), default='all')
    parser.add_argument('--case-list', type=Path, help='JSON array of exact case IDs to run')
    parser.add_argument('--output-dir', type=Path)
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--selftest', action='store_true')
    args = parser.parse_args()
    if args.selftest:
        selftest()
        return 0
    selected = [c for c in cases() if args.group == 'all' or c.group == args.group]
    if args.case_list:
        names = json.loads(args.case_list.read_text(encoding='utf-8'))
        available = {case.name: case for case in selected}
        if (not isinstance(names, list) or not names or
                any(not isinstance(name, str) or name not in available for name in names) or
                len(set(names)) != len(names)):
            parser.error('--case-list must contain unique IDs from the selected case inventory')
        selected = [available[name] for name in names]
    if args.list:
        print(json.dumps([dict(name=c.name, fault_model=c.model, group=c.group, command=list(c.args))
                          for c in selected], indent=2))
        return 0
    if args.output_dir:
        args.output_dir.mkdir(parents=True, exist_ok=True)
    root = Path(__file__).resolve().parent
    results = []
    for case in selected:
        started = time.monotonic()
        try:
            done = subprocess.run([sys.executable, str(root / case.args[0]), *case.args[1:]],
                                  cwd=root.parent, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, timeout=180, check=False)
            output = done.stdout
            passed = accepted(case, done.returncode, output)
            code = done.returncode
        except subprocess.TimeoutExpired as error:
            partial = error.stdout or ''
            if isinstance(partial, bytes):
                partial = partial.decode('utf-8', errors='replace')
            output = partial + f'\nFAIL: runner child exceeded {error.timeout} seconds\n'
            passed, code = False, None
        except OSError:
            output, passed, code = 'FAIL: runner could not start the child process\n', False, None
        results.append(dict(name=case.name, fault_model=case.model, passed=passed,
                            returncode=code, seconds=round(time.monotonic() - started, 3)))
        if args.output_dir:
            (args.output_dir / f'{case.name}.log').write_text(output, encoding='utf-8')
            (args.output_dir / 'results.json').write_text(json.dumps(results, indent=2) + '\n', encoding='utf-8')
        print(f'{"PASS" if passed else "FAIL"}: {case.name} ({results[-1]["seconds"]}s)', flush=True)
        if not passed:
            print(output, flush=True)
            return 1
    print(f'{len(results)}/{len(selected)} robustness gate cases passed (host only; NOT HIL)', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
