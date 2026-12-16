#!/usr/bin/env python3
"""Bounded recovery against frozen pre-refactor native wire/parser, NOT HIL."""
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import tempfile
from test_recovery_session_source import ROOT,build


def main():
    fixtures=ROOT/'scripts/testdata'
    meta=json.loads((fixtures/'session_codec_baseline.json').read_text())
    assert meta['commit']=='d56e7827a09453b21fb8c7c68f866c9931717f81'
    sources=[]
    for name,pin in meta['files'].items():
        source=fixtures/name
        if hashlib.sha256(source.read_bytes()).hexdigest()!=pin['fixture_sha256']:
            raise RuntimeError('frozen codec oracle changed: '+name)
        sources.append(source)
    assert len(sources)==2
    with tempfile.TemporaryDirectory(prefix='wqn-bounded-baseline-') as temp:
        directory=Path(temp);storage=directory/'storage';storage.mkdir()
        binary=build(directory,None,fixtures/'bounded_session_baseline_parity.cpp',sources)
        done=subprocess.run([str(binary),str(storage)],capture_output=True,text=True,timeout=60,
            env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
        print(done.stdout,end='',flush=True)
        if done.stderr or done.returncode not in (0,1):raise RuntimeError('baseline oracle infrastructure failure: '+done.stderr[:4000])
        if not re.search(r'Recovery session source: \d+ cases, \d+ checks, \d+ failures; production/SDK; NOT HIL',done.stdout):
            raise RuntimeError('baseline oracle assertions incomplete')
        print('Frozen d56e782 native wire/parse parity completed; actual current bounded source path; NOT HIL',flush=True)
        return done.returncode

if __name__=='__main__':raise SystemExit(main())
