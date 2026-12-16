#!/usr/bin/env python3
"""Frame existing candidate bytes for the device's untrusted staging receiver.

No serial access, network, source repair or native/online verification. The
nonce/MAC/ELF must come from the current device session; matching pins only
provide transport integrity. Successful output is never install permission.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct

HEADER = struct.Struct('<4s16s6s32sBHQ32s')
FILE = struct.Struct('<4sHBHQ32s')
MAX_TOTAL = 32 * 1024 * 1024
MAX_FILE = 8 * 1024 * 1024
MAX_CHECKPOINTS = 512
DAMAGED_FORMAT = 'wqn-outbox-damaged-native-candidate-v1'
MAX_SOURCE_PINS = 8 + 7*36 + 16448*3
MAX_PROVENANCE = 48 * 1024 * 1024


class BundleCommitUncertain(OSError):
    """Complete output linked, but directory persistence/cleanup unconfirmed."""


def pin(text, size):
    if not isinstance(text, str) or not re.fullmatch('[0-9a-f]{'+str(size*2)+'}', text) or not any(bytes.fromhex(text)):
        raise ValueError('INVALID_PIN')
    return bytes.fromhex(text)


def strict_pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError('DUPLICATE_JSON_KEY')
        result[key] = value
    return result


def stamp(value):
    return value.st_dev, value.st_ino, value.st_mode, value.st_size, value.st_mtime_ns, value.st_ctime_ns


def read_file(directory, name, maximum):
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
    with os.fdopen(fd, 'rb') as stream:
        before = os.fstat(stream.fileno())
        if not stat.S_ISREG(before.st_mode) or before.st_size <= 0 or before.st_size > maximum:
            raise ValueError('INPUT_TYPE_OR_SIZE')
        raw = stream.read(maximum+1)
        after = os.fstat(stream.fileno())
    if stamp(before) != stamp(after) or len(raw) != before.st_size:
        raise ValueError('INPUT_CHANGED')
    return raw


def inventory(directory, manifest_pin, domain):
    raw = read_file(directory, 'manifest.json', MAX_FILE)
    if hashlib.sha256(raw).digest() != manifest_pin:
        raise ValueError('MANIFEST_PIN_MISMATCH')
    manifest = json.loads(raw, object_pairs_hook=strict_pairs,
                          parse_constant=lambda _: (_ for _ in ()).throw(ValueError('NON_JSON_NUMBER')))
    if not isinstance(manifest, dict) or manifest.get('format') not in ('wqn-outbox-native-candidate-v1', 'wqn-outbox-native-candidate-v2', DAMAGED_FORMAT) or \
            manifest.get('domain') != domain or manifest.get('installation_ready') is not False or \
            manifest.get('repair_authorized') is not False or manifest.get('source_bytes_retained') is not True:
        raise ValueError('CANDIDATE_SCOPE_OR_AUTHORITY')
    files = manifest.get('files')
    reconstructed = manifest['format'] == DAMAGED_FORMAT
    auxiliary = 4 if reconstructed else 2
    if not isinstance(files, dict) or not auxiliary+1 <= len(files) <= auxiliary+MAX_CHECKPOINTS:
        raise ValueError('FILE_INVENTORY')
    checkpoints = len(files)-auxiliary
    roles = [(1, 0, 'manifest.json', MAX_FILE), (2, 0, 'proof.json', MAX_FILE)]
    if reconstructed:
        roles.append((5, 0, 'source-pins.v1', MAX_SOURCE_PINS))
    roles.append((3, 0, 'journal.v1', 4*1024*1024))
    roles.extend((4, slot, f'checkpoint-{slot:02d}.v1', (96 if domain == 'word' else 128)*1024+16)
                 for slot in range(checkpoints))
    extras = {'source-provenance.json'} if reconstructed else set()
    if set(os.listdir(directory)) != {r[2] for r in roles} | extras or \
            set(files) != {r[2] for r in roles[1:]} | extras:
        raise ValueError('FILE_INVENTORY')

    def check(name, value):
        digest = hashlib.sha256(value).digest()
        entry = files[name]
        if not isinstance(entry, dict) or set(entry) != {'bytes', 'sha256'} or \
                type(entry['bytes']) is not int or entry['bytes'] != len(value) or \
                pin(entry['sha256'], 32) != digest:
            raise ValueError('FILE_PIN_MISMATCH')
        return digest

    if reconstructed:
        # Full unresolved-range evidence is verified and stays with the host
        # archive. The device receives the compact exact source/offset index.
        check('source-provenance.json', read_file(directory, 'source-provenance.json', MAX_PROVENANCE))
    result = []
    for role, slot, name, maximum in roles:
        value = raw if name == 'manifest.json' else read_file(directory, name, maximum)
        digest = manifest_pin if name == 'manifest.json' else check(name, value)
        result.append((role, slot, name, len(value), digest, maximum))
    if sum(row[3] for row in result) > MAX_TOTAL:
        raise ValueError('TOTAL_SIZE')
    return result


def bundle(candidate, manifest_sha256, nonce, mac, firmware_elf_sha256, domain, output):
    if domain not in ('word', 'note'):
        raise ValueError('INVALID_DOMAIN')
    manifest_pin, challenge, address, firmware = pin(manifest_sha256, 32), pin(nonce, 16), pin(mac, 6), pin(firmware_elf_sha256, 32)
    if address[0] & 1:
        raise ValueError('MULTICAST_MAC')
    candidate, output = Path(candidate), Path(output)
    if output.resolve().is_relative_to(candidate.resolve()):
        raise ValueError('OUTPUT_INSIDE_CANDIDATE')
    if output.exists() or output.is_symlink():
        raise ValueError('OUTPUT_EXISTS')
    descriptor = os.open(candidate, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    temporary = output.with_name(output.name+'.incomplete')
    with _Directory(descriptor) as directory:
        before = os.fstat(directory)
        rows = inventory(directory, manifest_pin, domain)
        fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        with os.fdopen(fd, 'wb') as stream:
            digest = hashlib.sha256()

            def write(value):
                stream.write(value)
                digest.update(value)

            write(HEADER.pack(b'WQC2' if rows[2][0] == 5 else b'WQC1', challenge, address, firmware, 1 if domain == 'word' else 2,
                              len(rows), sum(row[3] for row in rows), manifest_pin))
            for index, (role, slot, name, size, sha, maximum) in enumerate(rows):
                raw = read_file(directory, name, maximum)
                if len(raw) != size or hashlib.sha256(raw).digest() != sha:
                    raise ValueError('INPUT_CHANGED')
                write(FILE.pack(b'WQCF', index, role, slot, size, sha))
                write(raw)
            stream.write(b'WQCE'+digest.digest())
            stream.flush()
            os.fsync(stream.fileno())
        # A long transfer framing pass cannot bless changed source inputs.
        if inventory(directory, manifest_pin, domain) != rows or stamp(os.fstat(directory)) != stamp(before) or \
                stamp(candidate.lstat()) != stamp(before):
            raise ValueError('INPUT_CHANGED')
        os.link(temporary, output, follow_symlinks=False) # Atomic publish, no overwrite.
        try:
            parent = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            try:
                os.fsync(parent)
                temporary.unlink()
                os.fsync(parent)
            finally:
                os.close(parent)
        except OSError as error:
            # Never claim rollback or delete another link after publication.
            raise BundleCommitUncertain('OUTPUT_DIRECTORY_PERSISTENCE_UNCERTAIN') from error
    return {'status': 'untrusted_candidate_stream_framed', 'files': len(rows),
            'payload_bytes': sum(row[3] for row in rows), 'installation_ready': False, 'repair_authorized': False}


class _Directory:
    def __init__(self, descriptor): self.descriptor = descriptor
    def __enter__(self): return self.descriptor
    def __exit__(self, *_): os.close(self.descriptor)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--candidate', required=True, type=Path)
    parser.add_argument('--manifest-sha256', required=True)
    parser.add_argument('--nonce', required=True)
    parser.add_argument('--mac', required=True, help='12 lowercase hexadecimal digits from this device session')
    parser.add_argument('--firmware-elf-sha256', required=True)
    parser.add_argument('--domain', required=True, choices=['word', 'note'])
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    try:
        result = bundle(args.candidate, args.manifest_sha256, args.nonce, args.mac,
                        args.firmware_elf_sha256, args.domain, args.output)
    except BundleCommitUncertain:
        print(json.dumps({'status': 'uncertain', 'reason': 'OUTPUT_DIRECTORY_PERSISTENCE_UNCERTAIN',
                          'installation_ready': False, 'repair_authorized': False}))
        return 2
    except (OSError, ValueError, TypeError, KeyError, UnicodeError, RecursionError) as error:
        print(json.dumps({'status': 'failed', 'reason': str(error) if isinstance(error, ValueError) else 'LOCAL_IO_OR_VALIDATION',
                          'repair_authorized': False}))
        return 1
    print(json.dumps(result))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
