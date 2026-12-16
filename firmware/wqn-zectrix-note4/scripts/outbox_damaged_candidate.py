"""Project native journal bytes from a fully inventoried damaged export."""

from collections import defaultdict
import struct

import outbox_checkpoint as checkpoint
import outbox_forensics as forensics

FORMAT = 'wqn-outbox-damaged-native-candidate-v1'
MAX_PACKAGE = 48 * 1024 * 1024


def source_pins(domain, provenance):
    layout = forensics.LAYOUTS[domain]
    prefix = layout.prefix
    rejected = 'wrej' if domain == 'word' else 'nrej'
    names = [prefix+suffix for suffix in ('.v1', '.rec', '.bak', '.tmp')] + [
        rejected+suffix for suffix in ('.v1', '.bak', '.tmp')]
    facts = provenance['facts']
    if not 0 < len(facts) <= forensics.MAX_RECORDS:
        raise ValueError('DAMAGED_SOURCE_INDEX_BOUND')
    body = bytearray(struct.pack('<5sBH', b'WQDS1', 1 if domain == 'word' else 2, len(facts)))
    for name in names:
        copy = provenance['copies'].get(name)
        body.extend(struct.pack('<I32s', copy['bytes'], bytes.fromhex(copy['sha256'])) if copy
                    else struct.pack('<I32s', 0xffffffff, b''))
    for fact in facts:
        origin = fact['sources'][0]
        role = names.index(origin['file'])
        frame, remainder = divmod(origin['offset'], layout.record.size)
        if remainder or role >= 3 or not 0 <= frame < forensics.MAX_RECORDS:
            raise ValueError('DAMAGED_SOURCE_INDEX_LOCATION')
        body.extend(struct.pack('<BH', role, frame))
    return bytes(body)


def project(api, source, source_pin, evidence, evidence_pin, review, options):
    original, rows, assessment, _ = api.verify(source, source_pin, evidence, evidence_pin)
    if review['state'] != 'read_only_review' or not assessment['query_complete']:
        api.fail('DAMAGED_SOURCE_OR_RECEIPTS_INCOMPLETE')
    domain = original['domain']
    stride = forensics.LAYOUTS[domain].record.size
    profile = original.get('storage_profile', forensics.LEGACY_PROFILE)
    limit = forensics.STORAGE_PROFILES[profile]['analysis_records']
    published = set(original['runtime_candidate_order'])
    names = {name for name, entry in original['files'].items()
             if entry['category'] in ('journal', 'rejected-journal')}

    # Index every scanned byte range, even if its frame cannot be interpreted.
    # These locators refer to the independently verified, untouched export.
    scans = {}
    for name in sorted(names):
        entry = original['files'][name]
        with forensics.open_regular(source/name) as stream:
            raw = stream.read(limit * stride + 1)
        if len(raw) != entry['bytes'] or forensics.sha256(raw) != entry['sha256']:
            api.fail('DAMAGED_SOURCE_CHANGED_OR_EXCEEDS_SCAN_BOUND')
        scans[name] = raw

    by_location = {}
    suspend, ack = defaultdict(list), set()
    unresolved = {}
    rows_by_request = defaultdict(list)
    for row in rows:
        name, offset = row['file'], row['offset']
        raw = scans[name][offset:offset+stride]
        ref = {'file': name, 'offset': offset, 'bytes': len(raw), 'sha256': forensics.sha256(raw)}
        if not raw or ref['bytes'] != row['bytes'] or ref['sha256'] != row.get('sha256'):
            api.fail('DAMAGED_SOURCE_SCAN_MISMATCH')
        location = (name, offset)
        by_location[location] = row, raw
        shape = forensics.recovery_frame_shape(raw, domain) if len(raw) == stride else 'partial-tail'
        # Unpublished or reject files must be readable before they can exclude
        # promotion. A corrupt file could hide a reject or suspension marker.
        if shape not in ('observation', 'marker'):
            if name not in published or shape == 'unsupported':
                api.fail('DAMAGED_DISPOSITION_INPUT_UNCERTAIN')
            unresolved[location] = {**ref, 'reason': shape}
            continue
        if name not in published and not row['identity_usable_for_lookup']:
            api.fail('DAMAGED_DISPOSITION_INPUT_UNCERTAIN')
        unresolved[location] = {**ref, 'reason': 'unselected_' + shape}
        request_id = row.get('request_id')
        if request_id:
            rows_by_request[request_id].append(row)
        if row.get('kind') == 'suspend' and request_id:
            suspend[request_id].append((location, raw))
        elif row.get('kind') == 'ack' and request_id:
            ack.add(request_id)
    if sum(row['bytes'] for row in rows) != sum(map(len, scans.values())):
        api.fail('DAMAGED_SOURCE_SCAN_INCOMPLETE')

    nvs = None
    if options:
        import outbox_nvs_context
        try:
            nvs = outbox_nvs_context.VerifiedContext(options['nvs_inputs'], options['nvs_inputs_pin'],
                source_pin, domain, options['sensitive_confirmed'])
        except outbox_nvs_context.ContextError as error:
            api.fail(str(error))
    material = checkpoint.Material(source, original, nvs)
    groups, selected, ids, journal = defaultdict(list), [], [], bytearray()
    for fact in sorted(review['facts'], key=lambda x: (x['session_id'].lower(), x['sequence'], x['request_id'])):
        locators = fact['sources']
        origin = locators[0]
        row, raw = by_location[origin['file'], origin['offset']]
        request = fact['request_id']
        reason = fact['state']
        parked = suspend[request]
        published_markers = [(where, mark) for where, mark in parked if where[0] in published]
        check = fact.get('checkpoint')
        preserve_suspend = False
        if reason == 'held_suspended_or_rejected':
            # Rejections cannot be inferred away from a retained suspension.
            rejected = any(other.get('request_id') == request and
                           original['files'][other['file']]['category'] == 'rejected-journal'
                           for other in rows_by_request.get(request, ()))
            preserve_suspend = (not rejected and bool(published_markers) and
                                len({mark for _, mark in parked}) == 1)
        append_ack = reason == 'requires_device_recheck'
        preserve_pending = reason == 'held_receipt' and fact['receipt_state'] == 'not_found' and request not in ack
        if append_ack or preserve_pending or preserve_suspend:
            if row['sequence'] >= 2**53 - 1:
                reason = 'held_sequence'
            else:
                try:
                    stamp = row['occurred_at']
                    if stamp[10:11] != 'T' or stamp.endswith('z'):
                        api.fail('UNREPRESENTABLE_DEVICE_TIMESTAMP')
                    api.instant(stamp)
                except api.EvidenceError:
                    reason = 'held_timestamp'
            if reason in ('held_sequence', 'held_timestamp'):
                for ref in locators:
                    unresolved[ref['file'], ref['offset']]['reason'] = reason
                continue
        if preserve_pending or preserve_suspend:
            check = material.validate(row)
        if not (append_ack or preserve_pending or preserve_suspend) or not check or check['state'] == 'held':
            for ref in locators:
                unresolved[ref['file'], ref['offset']]['reason'] = (
                    'held_checkpoint' if check and check['state'] == 'held' else reason)
            continue
        journal.extend(raw)
        for ref in locators:
            unresolved.pop((ref['file'], ref['offset']))
        record = {'request_id': request, 'session_id': fact['session_id'], 'sequence': fact['sequence'],
                  'sources': locators, 'disposition': 'pending'}
        if preserve_suspend:
            journal.extend(published_markers[0][1])
            record['disposition'] = 'suspended'
            record['suspend_sources'] = [unresolved.pop(where) for where, _ in published_markers]
            for ref in record['suspend_sources']:
                ref.pop('reason')
        if append_ack:
            ids.append(request)
            record.update(disposition='acknowledged', observation_id=fact['canonical_observation_id'])
        selected.append(record)
        groups[check['session_source']['file']].append({
            'request_id': request, 'session_id': fact['session_id'], 'append_ack': append_ack,
            **{key: check[key] for key in ('descriptor_source', 'eligibility_source',
                                          'nvs_session_context', 'unverified_context') if key in check},
        })
    if not groups:
        api.fail('DAMAGED_NO_REPLAYABLE_OBSERVATIONS')
    if len(journal)//stride + len(ids) > limit:
        api.fail('DAMAGED_PROJECTION_EXCEEDS_NATIVE_RECORD_BOUND')
    if nvs is not None:
        try:
            nvs.reverify()
        except outbox_nvs_context.ContextError as error:
            api.fail(str(error))
    provenance = {
        'source_manifest_sha256': source_pin,
        'evidence_manifest_sha256': evidence_pin,
        'copies': {name: {k: original['files'][name][k] for k in ('bytes', 'sha256')}
                   for name in sorted(names)},
        'facts': selected,
        'unresolved_ranges': list(unresolved.values()),
        'reconstructed_prefix_sha256': forensics.sha256(journal),
        'unknown_or_lost_facts_inferred': False,
    }
    return bytes(journal), ids, groups, provenance
