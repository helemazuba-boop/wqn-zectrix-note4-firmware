#!/usr/bin/env python3
"""Generate the Note4 1bpp Japanese word card fonts from the verified import."""
import argparse
import hashlib
import json
from pathlib import Path
from zipfile import ZipFile

from generate_ui_fonts import ROOT, font_data

FONT_SHA = 'c2f3b4d463500a2ddcd3849cded1fceeb9fd6d1c32e6cbecd568453ba50fc68f'
PACK_SHA = '85419d2f3f65e31cd894e95df3697552c43dd2dd7bd0823815d799f2ff90ca0c'
FONT_URL = (
    'https://github.com/google/fonts/tree/1179807583d55291a13604e30b6affd988d08bb4'
    '/ofl/notosansjp'
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('font', type=Path, help='Pinned NotoSansJP[wght].ttf')
    parser.add_argument('pack', type=Path, help='WQN-JA-HS-2020.zip')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    for path, expected in [(args.font, FONT_SHA), (args.pack, PACK_SHA)]:
        if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            parser.error(f'SHA-256 mismatch for {path}')
    with ZipFile(args.pack) as archive:
        entries = json.loads(archive.read('WQN-JA-HS-2020/wqn_import_all.json'))['entries']

    code = ['// Generated Japanese 1bpp fonts. See tools/ui/generate_word_fonts_ja.py.',
            '// Noto Sans JP. Copyright and SIL OFL in assets/word_fonts_ja_OFL.txt.',
            '#include "word_fonts.h"', '']
    manifest = {'source': FONT_URL, 'font_sha256': FONT_SHA, 'pack_sha256': PACK_SHA,
                'threshold': 96, 'fonts': []}
    for field, size, weight, name in [
        ('phonetic', 16, 400, 'wqn_word_ja_reading_16'),
        ('word', 24, 700, 'wqn_word_ja_headword_24'),
    ]:
        # Include the actual import readings, including the separator on the
        # merged card. The shared UI face covers Chinese glosses and labels.
        chars = set('□?')
        for entry in entries:
            chars.update(entry[field] or '')
        generated, info = font_data(
            args.font, size, sorted(map(ord, chars)), name, weight=weight)
        code.append(generated)
        manifest['fonts'].append(dict(info, source_field=field, weight=weight))

    for path, content in {
        ROOT / 'main/ui/word_fonts_ja.c': '\n'.join(code),
        ROOT / 'main/ui/assets/word_fonts_ja_manifest.json': json.dumps(manifest, indent=2) + '\n',
    }.items():
        if args.check:
            if not path.exists() or path.read_text() != content:
                raise SystemExit(f'FAIL: {path} differs; regenerate')
        else:
            path.write_text(content)


if __name__ == '__main__':
    main()
