#!/usr/bin/env python3
"""Native candidate production replay + raw evidence tests. NOT HIL."""
import argparse
import base64
import json
from pathlib import Path
import struct
import subprocess
import sys
import types
import unittest
from unittest.mock import patch

import outbox_candidate as baseline
import outbox_checkpoint as checkpoint
import outbox_forensics as f
import outbox_reconcile as api
import test_outbox_reconcile as fixtures

ROOT = Path(__file__).resolve().parents[1]
M = baseline


class CandidateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fixtures.M = api
        fixtures.ReconcileTests.setUpClass()
        cls.native = fixtures.ReconcileTests.native

    @classmethod
    def tearDownClass(cls):
        fixtures.ReconcileTests.tearDownClass()

    def context(self, domain='word', names=None, receipt_state=None):
        case = fixtures.ReconcileTests(); self.addCleanup(case.doCleanups)
        case.source(domain=domain, names=names)
        def transport(endpoint, token, body, allow, timeout):
            reply=case.reply(json.loads(body))
            for item in reply['data']['receipts']:
                state=receipt_state.get(item['request_id'])
                if state:
                    item.update(state=state, observation=None)
            return {'http_status': 200, 'raw': base64.b64encode(api.encoded(reply)).decode(), 'error': None}

        evidence, pin, _ = case.collect(transport if receipt_state else None)
        plan = api.review_plan(case.bundle, case.pin, evidence, pin)
        plan_dir = case.root/'review'; api.start_output(plan_dir)
        plan_pin = api.finish_output(plan_dir, 'plan.json', plan)
        self.case = case
        self.common = (api, case.bundle, case.pin, evidence, pin, plan_dir, plan_pin)
        self.output = case.root/'candidate'
        return plan

    def generate(self):
        result = M.generate(*self.common, self.output)
        self.pin = result['candidate_manifest_sha256']
        return result

    def verify(self, pin=None):
        return M.verify(*self.common, self.output, pin or self.pin)

    def test_word_candidate_preserves_full_raw_prefix_and_suspend(self):
        plan = self.context()
        before = {p.name:p.read_bytes() for p in self.case.bundle.iterdir()}
        self.generate()
        raw = (self.output/'journal.v1').read_bytes()
        source = (self.case.bundle/'wout.v1').read_bytes()
        self.assertEqual(raw[:len(source)],source)
        self.assertEqual(len(raw),len(source)+200)
        report = f.analyze(self.output/'journal.v1','word')
        self.assertEqual(report['native_error_code'],0)
        self.assertEqual(report['prefix_counts']['suspended'],1)
        self.assertEqual(report['prefix_counts']['pending'],0)
        self.assertEqual(report['prefix_counts']['acknowledged'],2)
        self.assertEqual(before,{p.name:p.read_bytes() for p in self.case.bundle.iterdir()})
        state = checkpoint.decode_session((self.output/'checkpoint-00.v1').read_bytes(),'word')['value']
        self.assertEqual(state['next_sequence'],10);self.assertEqual(state['position'],1)
        self.assertEqual(plan['proposed_operations'][0]['expected_local_checkpoint']['next_phase'],state['phase'])
        manifest=json.loads((self.output/'manifest.json').read_text())
        self.assertFalse(manifest['installation_ready']);self.assertFalse(manifest['repair_authorized'])
        self.assertIn('word_nvs_pause_not_exported',manifest['blocking_preconditions'])
        self.assertIn('target_firmware_native_build_not_attested',manifest['blocking_preconditions'])
        for p in self.output.iterdir(): self.assertEqual(p.stat().st_mode&0o777,0o600)
        self.assertEqual(self.output.stat().st_mode&0o777,0o700)

    def note_context(self):
        raw=bytearray((self.native/'note/healthy.bin').read_bytes());size=f.LAYOUTS['note'].record.size
        for index,second in [(0,1),(2,2),(4,3)]:
            at=index*size;stamp=f'2026-11-05T00:00:0{second}Z'.encode()
            raw[at+169:at+202]=stamp+b'\0'*(33-len(stamp))
            struct.pack_into('<I',raw,at+size-4,f.journal_crc(raw[at:at+size-4]))
        self.context('note',{'nout.v1':bytes(raw),'nses.v1':'checkpoint-session.bin'})

    def test_note_replays_all_partitions_and_keeps_latest_pin(self):
        self.note_context()
        self.generate()
        state=checkpoint.decode_session((self.output/'checkpoint-00.v1').read_bytes(),'note')['value']
        self.assertEqual(state['items'][0]['last_opened_at'],'2026-11-05T00:00:03Z')
        self.assertEqual(state['next_sequence'],10)
        self.assertEqual(self.verify()['status'],'native_candidate_verified')

    def multi_word_context(self, damaged=False):
        session=bytearray((self.native/'word/checkpoint-session.bin').read_bytes())
        other_sid='11111111-1111-1111-1111-111111111112'
        original_sid=b'11111111-1111-1111-1111-111111111111'
        at=session.index(original_sid);session[at:at+36]=other_sid.encode();session[16+3]=1
        struct.pack_into('<I',session,12,f.journal_crc(session[16:]))
        journal=bytearray((self.native/'word/healthy.bin').read_bytes());size=200
        for offset in range(0,len(journal),size):
            if journal[offset+6]!=3: journal[offset+8]=1
            journal[offset+24]=ord('a')
            if journal[offset+6]==1: journal[offset+89:offset+125]=other_sid.encode()
            struct.pack_into('<I',journal,offset+196,f.journal_crc(journal[offset:offset+196]))
        primary = (self.native/'word/healthy.bin').read_bytes() + journal
        sources = {'wout.v1': bytes(primary), 'wsq.v1': 'checkpoint-session.bin', 'wsr.v1': bytes(session)}
        if damaged:
            sources['wout.v1'] += b'torn'
        self.context(names=sources)

    def test_every_word_mode_uses_the_same_complete_candidate_journal(self):
        self.multi_word_context()
        self.generate()
        proof=json.loads((self.output/'proof.json').read_text())
        self.assertEqual(len(proof['sessions']),2)
        self.assertEqual(len((self.output/'journal.v1').read_bytes()),2400)
        self.assertEqual(sum(s['native']['matching_proposals'] for s in proof['sessions']),2)
        self.assertEqual(self.verify()['status'],'native_candidate_verified')

    def cross_window_context(self, target, shuffle=False, with_round=True):
        mode = 'shuffle' if shuffle else 'sequential'
        stem = 'wsh' if shuffle else 'wsq'
        descriptor = 'wl' + '1' * 24 + '.v1'
        eligibility = 'we' + '4' * 24 + '.v1'
        journal = bytearray((self.native/'word/healthy.bin').read_bytes())
        for index, ordinal in ((0, 2), (1, 2), (2, 3), (4, target - 1)):
            offset = 200 * index
            journal[offset+8] = 5 if shuffle else 0
            struct.pack_into('<I', journal, offset+20, ordinal + 1)
            if journal[offset+6] == 1:
                journal[offset+126:offset+162] = f'00000000-0000-0000-0000-{ordinal:012d}'.encode()
            struct.pack_into('<I', journal, offset+196, f.journal_crc(journal[offset:offset+196]))
        source = {'wout.v1': bytes(journal), stem+'.v1': f'checkpoint-{mode}-session.bin',
                  descriptor: f'checkpoint-{mode}-descriptor.bin'}
        if shuffle and with_round:
            def wire_text(value):
                return struct.pack('<H', len(value)) + value.encode('ascii')
            scope = '33333333-3333-3333-3333-333333333333'
            strings = ('44444444-4444-4444-4444-444444444444', scope, 'c'*64, 'd'*64, '0'*1042)
            payload = (struct.pack('<IQ', 7, 0) + b''.join(map(wire_text, strings)) + struct.pack('<H', 1) +
                       wire_text(scope) + wire_text('a'*64) + struct.pack('<QQ', 1, 2))
            source[eligibility] = struct.pack('<IHHII', 0x4c455157, 1, 0, len(payload),
                                             f.journal_crc(payload)) + payload
        plan = self.context(names=source)
        return plan, stem+'.v1', descriptor, eligibility if shuffle and with_round else '-'

    def test_local_word_cross_window_uses_full_replay_and_frozen_round(self):
        for shuffle, target in ((False, 6), (True, 42)):
            with self.subTest(mode='shuffle' if shuffle else 'sequential'):
                plan, _, descriptor, eligibility = self.cross_window_context(target, shuffle)
                preview = plan['proposed_operations'][0]['checkpoint_candidate']
                self.assertEqual(preview['segment_position'], target)
                self.assertNotIn('position', preview)
                self.generate()
                proof = json.loads((self.output/'proof.json').read_text())['sessions'][0]
                self.assertEqual(proof['source_descriptor'], descriptor)
                if shuffle:
                    self.assertEqual(proof['source_eligibility'], eligibility)
                    self.assertEqual(proof['source_eligibility_sha256'], f.sha256((self.case.bundle/eligibility).read_bytes()))
                else:
                    self.assertNotIn('source_eligibility', proof)
                state = checkpoint.decode_session((self.output/'checkpoint-00.v1').read_bytes(),'word')['value']
                expected = range(10, 42) if shuffle else range(6, 38)
                self.assertEqual([item['ordinal'] for item in state['items']], list(expected))
                self.assertEqual((state['start_index'], state['next_sequence'], state['position']),
                                 (1000, 10, 32 if shuffle else 0))
                self.assertEqual((state['cursor'], state['has_more'], state['active']),
                                 ('42', 0, 0) if shuffle else ('38', 1, 1))
                self.assertEqual(self.verify()['status'], 'native_candidate_verified')

    def test_cross_window_shuffle_without_frozen_round_holds(self):
        plan, _, _, _ = self.cross_window_context(42, shuffle=True, with_round=False)
        self.assertEqual(plan['proposed_operations'], [])
        with self.assertRaisesRegex(api.EvidenceError, 'NATIVE_NO_ACK_PROPOSALS'):
            self.generate()

    def test_missing_checkpoint_has_no_native_candidate(self):
        self.context(names={'wout.v1':'healthy.bin'})
        with self.assertRaisesRegex(api.EvidenceError,'NATIVE_NO_ACK_PROPOSALS'):self.generate()
        self.assertFalse(self.output.exists())

    def test_unmodeled_session_bytes_cannot_be_normalized_away(self):
        session=bytearray((self.native/'word/checkpoint-session.bin').read_bytes());session[6]=1
        self.context(names={'wout.v1':'healthy.bin','wsq.v1':bytes(session)})
        with self.assertRaisesRegex(api.EvidenceError,'NATIVE_SESSION_ROUNDTRIP_NOT_EXACT'):self.generate()
        self.assertTrue((self.output/'.incomplete').exists())
        self.assertFalse((self.output/'manifest.json').exists())

    def test_forged_approval_and_new_hashes_do_not_bypass_recomputation(self):
        self.context();self.generate()
        path=self.output/'journal.v1';raw=bytearray(path.read_bytes());raw[-1]^=1;path.write_bytes(raw)
        manifest=json.loads((self.output/'manifest.json').read_text())
        manifest.update(installation_ready=True,repair_authorized=True,blocking_preconditions=[])
        manifest['files']['journal.v1']['sha256']=f.sha256(raw)
        saved=api.encoded(manifest);(self.output/'manifest.json').write_bytes(saved)
        with self.assertRaisesRegex(api.EvidenceError,'NATIVE_CANDIDATE_DIFFERS_FROM_RECOMPUTED_BYTES'):
            self.verify(f.sha256(saved))

    def test_changed_plan_cannot_rebind_the_candidate(self):
        self.context()
        saved=json.loads((self.common[5]/'plan.json').read_text());saved['proposed_operations']=[]
        raw=api.encoded(saved);(self.common[5]/'plan.json').write_bytes(raw)
        self.common=(*self.common[:-1],f.sha256(raw))
        with self.assertRaisesRegex(api.EvidenceError,'PLAN_DIFFERS_FROM_EVIDENCE'):self.generate()

    def test_unlisted_candidate_files_are_rejected(self):
        self.context();self.generate();(self.output/'extra').write_bytes(b'unknown')
        with self.assertRaisesRegex(api.EvidenceError,'NATIVE_CANDIDATE_FILE_INVENTORY_MISMATCH'):self.verify()

    def damaged_context(self, domain='word', receipt_state=None, conflicting=False, extra=None):
        prefix = f.LAYOUTS[domain].prefix
        size = f.LAYOUTS[domain].record.size
        clean = (self.native/domain/'healthy.bin').read_bytes()
        primary = bytearray(clean)
        primary[2*size-1] ^= 1
        backup = bytearray(clean)
        backup[size-1] ^= 1
        if conflicting:
            at = 4*size
            backup[at+9] ^= 1
            struct.pack_into('<I', backup, at+size-4, f.journal_crc(backup[at:at+size-4]))
        names = {prefix+'.v1': bytes(primary)+b'torn', prefix+'.bak': bytes(backup),
                 ('wsq.v1' if domain == 'word' else 'nses.v1'): 'checkpoint-session.bin', **(extra or {})}
        return self.context(domain, names, receipt_state)

    def test_damaged_candidate_replays_word_and_note_with_suspended_rows(self):
        for domain in ('word', 'note'):
            with self.subTest(domain=domain):
                plan = self.damaged_context(domain)
                before = {p.name: p.read_bytes() for p in self.case.bundle.iterdir()}
                self.assertEqual(plan['proposed_operations'], [])
                result = M.generate(*self.common, self.output, rebuild_damaged=True)
                self.assertEqual(result['status'], 'damaged_native_candidate_prepared')
                self.assertEqual(result['proposed_operations'], 2)
                manifest = json.loads((self.output/'manifest.json').read_bytes())
                self.assertEqual(manifest['format'], 'wqn-outbox-damaged-native-candidate-v1')
                self.assertFalse(manifest['installation_ready'])
                self.assertFalse(manifest['repair_authorized'])
                counts = f.analyze(self.output/'journal.v1', domain)['prefix_counts']
                self.assertEqual((counts['acknowledged'], counts['pending'], counts['suspended']), (2, 0, 1))
                proof = json.loads((self.output/'source-provenance.json').read_bytes())
                self.assertEqual(len(proof['facts']), 3)
                self.assertEqual(len(proof['facts'][-1]['sources']), 2)
                self.assertEqual(sum(row['reason'] == 'damaged' for row in proof['unresolved_ranges']), 2)
                self.assertTrue(any(row['reason']=='partial-tail' for row in proof['unresolved_ranges']))
                self.assertEqual(before, {p.name: p.read_bytes() for p in self.case.bundle.iterdir()})
                self.assertEqual(M.verify(*self.common, self.output, result['candidate_manifest_sha256'],
                    rebuild_damaged=True)['status'], 'native_candidate_verified')

    def test_damaged_candidate_keeps_not_found_pending_and_holds_old_ack(self):
        missing = {'request-one-00001': 'not_found', 'request-two-00002': 'not_found',
                   'request-three-003': 'not_found'}
        self.damaged_context(receipt_state=missing)
        result = M.generate(*self.common, self.output, rebuild_damaged=True)
        self.assertEqual(result['proposed_operations'], 0)
        proof = json.loads((self.output/'source-provenance.json').read_bytes())
        states = {fact['request_id']: fact['disposition'] for fact in proof['facts']}
        self.assertEqual(states, {'request-two-00002': 'suspended', 'request-three-003': 'pending'})
        self.assertTrue(any(row['reason']=='held_receipt' for row in proof['unresolved_ranges']))
        counts = f.analyze(self.output/'journal.v1', 'word')['prefix_counts']
        self.assertEqual((counts['acknowledged'], counts['pending'], counts['suspended']), (0, 1, 1))

    def test_damaged_candidate_holds_conflicting_variants_and_detects_provenance_change(self):
        self.damaged_context(conflicting=True)
        result = M.generate(*self.common, self.output, rebuild_damaged=True)
        path = self.output/'source-provenance.json'
        proof = json.loads(path.read_bytes())
        self.assertEqual(result['proposed_operations'], 1)
        self.assertEqual(sum(row['reason']=='held_identity_conflict' for row in proof['unresolved_ranges']), 2)
        proof['unresolved_ranges'].pop()
        path.write_bytes(api.encoded(proof))
        with self.assertRaisesRegex(api.EvidenceError, 'NATIVE_CANDIDATE_DIFFERS_FROM_RECOMPUTED_BYTES'):
            M.verify(*self.common, self.output, result['candidate_manifest_sha256'], rebuild_damaged=True)

    def test_damaged_candidate_holds_bad_time_and_unincrementable_sequence(self):
        size = f.LAYOUTS['word'].record.size
        clean = (self.native/'word/healthy.bin').read_bytes()
        raw = bytearray(clean)
        raw[2*size-1] ^= 1
        missing = {'request-three-003': 'not_found'}
        at = 4*size
        invalid_time = b'not-a-timestamp'
        raw[at+163:at+196] = invalid_time+b'\0'*(33-len(invalid_time))
        struct.pack_into('<I', raw, at+size-4, f.journal_crc(raw[at:at+size-4]))
        max_sequence = bytearray(clean[at:at+size])
        max_request = b'damaged-max-sequence'
        max_sequence[24:89] = max_request+b'\0'*(65-len(max_request))
        struct.pack_into('<Q', max_sequence, 12, 2**53 - 1)
        struct.pack_into('<I', max_sequence, size-4, f.journal_crc(max_sequence[:-4]))
        raw.extend(max_sequence)
        missing[max_request.decode()] = 'not_found'
        self.context(names={'wout.v1': bytes(raw), 'wsq.v1': 'checkpoint-session.bin'}, receipt_state=missing)
        M.generate(*self.common, self.output, rebuild_damaged=True)
        proof = json.loads((self.output/'source-provenance.json').read_bytes())
        self.assertEqual({fact['request_id'] for fact in proof['facts']}, {'request-one-00001', 'request-two-00002'})
        unresolved = {(row['offset'], row['reason']) for row in proof['unresolved_ranges']}
        self.assertIn((at, 'held_timestamp'), unresolved)
        self.assertIn((5*size, 'held_sequence'), unresolved)

    def test_damaged_candidate_refuses_corrupt_rejection_evidence(self):
        self.damaged_context(extra={'wrej.v1': b'torn-reject'})
        with self.assertRaisesRegex(api.EvidenceError, 'DAMAGED_DISPOSITION_INPUT_UNCERTAIN'):
            M.generate(*self.common, self.output, rebuild_damaged=True)
        self.assertFalse(self.output.exists())

    def damaged_pages(self, domain, count):
        layout = f.LAYOUTS[domain]
        size = layout.record.size
        clean = (self.native/domain/'healthy.bin').read_bytes()
        first, second = bytearray(clean[size:2*size]), bytearray(clean[:size])
        first[-1] ^= 1
        second[-1] ^= 1
        for index in range(count):
            row = bytearray(clean[4*size:5*size])
            if domain == 'word':
                struct.pack_into('<Q', row, 12, index+9)
            else:
                struct.pack_into('<QQ', row, 10, index+9, index+10)
            request = f'damaged-recovery-{index:04d}'.encode()
            at = layout.request_offset
            row[at:at+65] = request+b'\0'*(65-len(request))
            struct.pack_into('<I', row, size-4, f.journal_crc(row[:-4]))
            # Interleave the copies so frame order is reconstructed by the
            # retained session sequence, including records across pages.
            (first if index%2==0 else second).extend(row)
        stem = 'wsq' if domain == 'word' else 'nses'
        self.context(domain, {layout.prefix+'.v1': bytes(first), layout.prefix+'.rec': bytes(second),
                              stem+'.v1': 'checkpoint-session.bin'})

    def test_damaged_candidate_replays_more_than_a_recovery_page(self):
        self.damaged_pages('word', 36)
        result = M.generate(*self.common, self.output, rebuild_damaged=True)
        self.assertEqual(result['proposed_operations'], 36)
        manifest = json.loads((self.output/'manifest.json').read_bytes())
        self.assertEqual(manifest['recovered_facts'], 36)
        proof = json.loads((self.output/'source-provenance.json').read_bytes())
        self.assertEqual([fact['sequence'] for fact in proof['facts']], list(range(9,45)))
        state = checkpoint.decode_session((self.output/'checkpoint-00.v1').read_bytes(), 'word')['value']
        self.assertEqual(state['next_sequence'], 45)

    def test_damaged_prefix_can_exceed_note_live_queue_before_authenticated_acks(self):
        self.damaged_pages('note', 1001)
        result = M.generate(*self.common, self.output, rebuild_damaged=True)
        self.assertEqual(result['proposed_operations'], 1001)
        report = f.analyze(self.output/'journal.v1', 'note')
        self.assertEqual(report['native_error_code'], 0)
        self.assertEqual((report['prefix_counts']['acknowledged'], report['prefix_counts']['pending']), (1001, 0))

    def test_damaged_candidate_replays_two_word_modes_in_one_journal(self):
        self.multi_word_context(damaged=True)
        result = M.generate(*self.common, self.output, rebuild_damaged=True)
        self.assertEqual(result['proposed_operations'], 4)
        proof = json.loads((self.output/'proof.json').read_bytes())
        self.assertEqual(len(proof['sessions']), 2)
        self.assertEqual([data['native']['matching_proposals'] for data in proof['sessions']], [2, 2])
        self.assertEqual([data['native']['checkpoint_next_sequence'] for data in proof['sessions']], [10, 10])

    def test_damaged_cli_requires_opt_in_for_generate_and_verify(self):
        self.damaged_context()
        with self.assertRaisesRegex(api.EvidenceError, 'NATIVE_NO_ACK_PROPOSALS'):
            M.generate(*self.common, self.output)
        self.check_candidate_cli('--rebuild-damaged')

    def test_native_failure_preserves_incomplete_state(self):
        self.context()
        with patch.object(M,'Driver',side_effect=M.NativeError('NATIVE_BUILD_FAILED',b'synthetic compiler diagnosis')):
            with self.assertRaisesRegex(api.EvidenceError,'NATIVE_BUILD_FAILED'):self.generate()
        self.assertTrue((self.output/'.incomplete').exists())
        saved=json.loads((self.output/'native-error.json').read_text())
        self.assertEqual(saved['reason'],'NATIVE_BUILD_FAILED')
        self.assertEqual(saved['diagnostic'],'synthetic compiler diagnosis')
        self.assertFalse((self.output/'manifest.json').exists())

    def test_source_pin_is_checked_after_native_execution(self):
        self.context();run=M.Driver.run
        def changed(driver,*args):
            result=run(driver,*args)
            (self.case.bundle/'wout.v1').write_bytes(b'changed after native copy')
            return result
        with patch.object(M.Driver,'run',changed):
            with self.assertRaises(api.EvidenceError):self.generate()
        self.assertTrue((self.output/'.incomplete').exists())

    def test_receipt_pin_is_checked_after_native_execution(self):
        self.context();run=M.Driver.run
        def changed(driver,*args):
            result=run(driver,*args)
            receipt=next(self.common[3].glob('response-*.json'))
            receipt.write_bytes(receipt.read_bytes()+b' ')
            return result
        with patch.object(M.Driver,'run',changed):
            with self.assertRaisesRegex(api.EvidenceError,'EVIDENCE_FILE_CHANGED'):self.generate()
        self.assertTrue((self.output/'.incomplete').exists())
        self.assertFalse((self.output/'manifest.json').exists())

    def test_plan_pin_is_checked_after_native_execution(self):
        self.context();run=M.Driver.run
        def changed(driver,*args):
            result=run(driver,*args)
            plan=self.common[5]/'plan.json'
            plan.write_bytes(plan.read_bytes()+b' ')
            return result
        with patch.object(M.Driver,'run',changed):
            with self.assertRaisesRegex(api.EvidenceError,'PLAN_CHANGED_DURING_NATIVE_EXECUTION'):self.generate()
        self.assertTrue((self.output/'.incomplete').exists())
        self.assertFalse((self.output/'manifest.json').exists())

    def test_cli_native_generation_and_offline_verification(self):
        self.context()
        self.check_candidate_cli()

    def check_candidate_cli(self, *options):
        common=[*options,'--source-bundle',str(self.common[1]),'--source-manifest-sha256',self.common[2],
            '--evidence',str(self.common[3]),'--evidence-manifest-sha256',self.common[4],
            '--plan',str(self.common[5]),'--plan-sha256',self.common[6]]
        base=[sys.executable,str(ROOT/'scripts/outbox_reconcile.py')]
        run=subprocess.run(base+['candidate',*common,'--output',str(self.output)],capture_output=True,text=True,timeout=90)
        self.assertEqual(run.returncode,0,run.stderr)
        pin=json.loads(run.stdout)['candidate_manifest_sha256']
        run=subprocess.run(base+['verify-candidate',*common,'--candidate',str(self.output),
            '--candidate-manifest-sha256',pin],capture_output=True,text=True,timeout=90)
        self.assertEqual(run.returncode,0,run.stderr)
        self.assertFalse(json.loads(run.stdout)['installation_ready'])


class SemanticResult(unittest.TextTestResult):
    def printErrors(self):
        self.printErrorList('ERROR',self.errors)
        for case,error in self.failures:
            self.stream.writeln('FAIL native-candidate: '+self.getDescription(case))
            self.stream.writeln(error.strip().splitlines()[-1][:200])


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation',choices=('trust-candidate','normalize-unknown-session',
                                            'skip-final-receipts','skip-final-plan-pin'))
    parser.add_argument('--scope', choices=('all', 'intact', 'damaged'), default='all')
    args=parser.parse_args()
    global M
    if args.mutation:
        body=(ROOT/'scripts/outbox_candidate.py').read_text()
        if args.mutation=='trust-candidate':
            old='if actual != expected:'
            if body.count(old)!=1:raise ValueError('native verifier mutation boundary drift')
            body=body.replace(old,'if False:')
        if args.mutation=='skip-final-receipts':
            old='if api.review_plan(source, source_pin, evidence, evidence_pin, **options) != plan:'
            if body.count(old)!=1:raise ValueError('final receipt validation mutation boundary drift')
            body=body.replace(old,'if options and api.review_plan(source, source_pin, evidence, evidence_pin, **options) != plan:')
        if args.mutation=='skip-final-plan-pin':
            old='if current_saved != plan or f.sha256(current_raw) != plan_pin:'
            if body.count(old)!=1:raise ValueError('final plan validation mutation boundary drift')
            body=body.replace(old,'if False:')
        M=types.ModuleType('native_candidate_under_test');M.__file__=str(ROOT/'scripts/outbox_candidate.py')
        exec(compile(body,M.__file__,'exec'),M.__dict__)
        if args.mutation=='normalize-unknown-session':
            template=M.native_template()
            old='SessionBytes(original) != original_session'
            if template.count(old)!=1:raise ValueError('native roundtrip mutation boundary drift')
            M.native_template=lambda:template.replace(old,'false')
    names = unittest.defaultTestLoader.getTestCaseNames(CandidateTests)
    suite = unittest.TestSuite(CandidateTests(name) for name in names if args.scope == 'all' or
        name.startswith('test_damaged_') == (args.scope == 'damaged'))
    result=unittest.TextTestRunner(verbosity=2,resultclass=SemanticResult if args.mutation else unittest.TextTestResult).run(suite)
    print(f'Native outbox candidate: {result.testsRun} scenarios, {len(result.failures)} failures, {len(result.errors)} errors (NOT HIL)',flush=True)
    return 0 if result.wasSuccessful() else 1


if __name__=='__main__':raise SystemExit(main())
