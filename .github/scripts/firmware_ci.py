"""Plan the firmware CI run and verify the jobs and per-case receipts."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
PROJECT = ROOT / 'firmware/wqn-zectrix-note4'
RUNNER = PROJECT / 'scripts/run_robustness_gate.py'
README = {'README.md', 'README.en.md', 'README.zh-CN.md'}
ASSETS = re.compile(r'assets/readme/(?:[^/]+/)*[^/]+\.(?:png|svg|webp)')
FULL_JOBS = (
    'robustness', 'diagnostic-evidence', 'audio-timeout', 'rtc-timekeep', 'wake-and-timer',
    'audio-codec', 'button-input', 'fault-diagnostics', 'storage-schema', 'contract', 'hil-log', 'build',
)
SHA = re.compile(r'[a-f0-9]{40}')


def git(*args):
    return subprocess.check_output(['git', *args], cwd=ROOT)


def read_json(path):
    return json.loads(Path(path).read_text(encoding='utf-8'))


def write_json(path, data):
    Path(path).write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')


def docs_path(path):
    if ASSETS.fullmatch(path) or path == 'assets/readme/provenance.json':
        return True
    document = path.removeprefix('firmware/wqn-zectrix-note4/')
    return document in README or (document.startswith('docs/') and document.endswith('.md'))


def changed_paths(base, sha):
    if not SHA.fullmatch(base):
        return []
    try:
        if git('rev-parse', f'{sha}^1').decode().strip() != base:
            return []
        # A rename is a deletion and an addition so both paths must be allowed.
        raw = git('diff', '--name-only', '-z', '--no-renames', base, sha, '--')
        return raw.decode().split('\0')[:-1]
    except (subprocess.CalledProcessError, UnicodeError):
        return []


def checked_sha():
    return git('rev-parse', 'HEAD').decode().strip()


def inventory():
    output = subprocess.check_output([sys.executable, str(RUNNER), '--list'], cwd=PROJECT)
    cases = json.loads(output)
    if not cases or len({case['name'] for case in cases}) != len(cases):
        raise ValueError('empty robustness inventory or duplicate case IDs')
    return cases


def distribute(cases, count, weights):
    if not 0 < count <= len(cases):
        raise ValueError('each robustness shard needs at least one case')

    def weight(case):
        return weights['cases'].get(case['name'], weights['scripts'].get(case['command'][0], 2))

    assignments = [[] for _ in range(count)]
    estimates = [0] * count
    for case in sorted(cases, key=lambda case: (-weight(case), case['name'])):
        index = min(range(count), key=estimates.__getitem__)
        estimates[index] += weight(case)
        assignments[index].append(case['name'])
    print('Robustness shard estimates (seconds):', estimates)
    # Preserve the existing execution order within each shard.
    order = {case['name']: index for index, case in enumerate(cases)}
    return [sorted(names, key=order.__getitem__) for names in assignments]


def make_plan(args):
    sha = checked_sha()
    paths = changed_paths(args.base, sha)
    docs_only = bool(paths) and all(docs_path(path) for path in paths)
    plan = {'sha': sha, 'route': 'docs' if docs_only else 'full', 'paths': paths}
    if not docs_only:
        cases = inventory()
        weights = read_json(Path(__file__).with_name('robustness-weights.json'))
        plan['shards'] = distribute(cases, min(args.shards, len(cases)), weights)
        print(f'Scheduled {len(cases)} robustness cases')
    write_json(args.plan, plan)
    print(f"Firmware CI route: {plan['route']}")
    if output := os.environ.get('GITHUB_OUTPUT'):
        with open(output, 'a', encoding='utf-8') as stream:
            print(f"route={plan['route']}", file=stream)
            print(f"matrix={json.dumps(list(range(len(plan.get('shards', [])))))}", file=stream)


def read_plan(path):
    plan = read_json(path)
    if plan['sha'] != checked_sha():
        raise ValueError('CI plan belongs to a different checkout')
    return plan


def run_shard(args):
    plan = read_plan(args.plan)
    if plan['route'] != 'full' or not 0 <= args.shard < len(plan['shards']):
        raise ValueError('unexpected robustness shard')
    args.results.mkdir(parents=True, exist_ok=False)
    selection = args.results / 'selection.json'
    write_json(selection, plan['shards'][args.shard])
    runner = [sys.executable, str(RUNNER)]
    subprocess.run([*runner, '--selftest'], cwd=PROJECT, check=True)
    status = subprocess.run(
        [*runner, '--case-list', str(selection), '--output-dir', str(args.results)], cwd=PROJECT,
    ).returncode
    results = args.results / 'results.json'
    if results.is_file():
        write_json(args.results / 'receipt.json', {
            'sha': plan['sha'], 'shard': args.shard, 'cases': read_json(results),
        })
    return status


def verify_receipts(plan, receipts, expected):
    scheduled = [case for shard in plan['shards'] for case in shard]
    if not expected or len(scheduled) != len(expected) or set(scheduled) != expected:
        raise ValueError('shard plan does not cover the current unique case inventory')
    paths = list(receipts.glob('firmware-shard-*/receipt.json'))
    if len(paths) != len(plan['shards']):
        raise ValueError(f'expected {len(plan["shards"])} shard receipts, received {len(paths)}')
    for index, cases in enumerate(plan['shards']):
        path = receipts / f'firmware-shard-{index}' / 'receipt.json'
        receipt = read_json(path)
        if receipt['sha'] != plan['sha'] or receipt['shard'] != index:
            raise ValueError(f'wrong checkout or shard identity in {path}')
        seen = [case['name'] for case in receipt['cases']]
        if seen != cases or any(case.get('passed') is not True for case in receipt['cases']):
            raise ValueError(f'missing, unexpected, duplicate or failed cases in shard {index}')
    print(f'Verified {len(expected)} passing cases in {len(paths)} shards')


def verify_jobs(route, jobs):
    if route not in ('docs', 'full'):
        raise ValueError('unknown CI route')
    expected = {'prepare': 'success', 'docs': 'success' if route == 'docs' else 'skipped'}
    expected.update({job: 'success' if route == 'full' else 'skipped' for job in FULL_JOBS})
    bad = [f'{job}={jobs.get(job, {}).get("result")}' for job, result in expected.items()
           if jobs.get(job, {}).get('result') != result]
    if bad:
        raise ValueError('unexpected job results: ' + ', '.join(bad))


def verify_gate(args):
    plan = read_plan(args.plan)
    verify_jobs(plan['route'], json.loads(os.environ['CI_JOB_RESULTS']))
    if plan['route'] == 'docs':
        if not plan['paths'] or not all(docs_path(path) for path in plan['paths']):
            raise ValueError('documentation route has unapproved paths')
    else:
        verify_receipts(plan, args.results, {case['name'] for case in inventory()})
    print(f"Firmware CI Gate passed ({plan['route']})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    prepare = sub.add_parser('prepare')
    prepare.add_argument('--base', default='')
    prepare.add_argument('--shards', type=int, default=4)
    prepare.set_defaults(run=make_plan)
    shard = sub.add_parser('shard')
    shard.add_argument('--shard', type=int, required=True)
    shard.add_argument('--results', type=Path, required=True)
    shard.set_defaults(run=run_shard)
    gate = sub.add_parser('gate')
    gate.add_argument('--results', type=Path, required=True)
    gate.set_defaults(run=verify_gate)
    for command in (prepare, shard, gate):
        command.add_argument('--plan', type=Path, required=True)
    args = parser.parse_args()
    try:
        return args.run(args)
    except (KeyError, ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'Firmware CI failed: {error}\n')


if __name__ == '__main__':
    raise SystemExit(main())
