#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run and check the single-version Edict fan-out fixture on Linux."""
import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def run(binary, root, base):
    hub = base / 'hub'
    with (base / 'trace.jsonl').open('w+') as trace:
        with subprocess.Popen([str(binary), '--hub', str(hub), str(root)],
                              stdout=trace, stderr=subprocess.PIPE, text=True,
                              env={**os.environ, 'AGENTC_HUB_TIMING': '1'},
                              start_new_session=True) as proc:
            try:
                _, stderr = proc.communicate(timeout=12)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.communicate()
                raise RuntimeError('fan-out supervisor timed out') from None
        trace.seek(0)
        events = [json.loads(line) for line in trace]
    return proc.returncode, stderr, events, hub


def verify(events, hub):
    def matching(kind):
        return [event for event in events if event['kind'] == kind]

    def each_reader(kind):
        records = matching(kind)
        by_pid = {event['pid']: event for event in records}
        require(len(records) == 2 and set(by_pid) == set(readers.values()),
                f'expected exactly one {kind} event per reader')
        return {name: by_pid[pid] for name, pid in readers.items()}

    require(not matching('error'), 'unexpected hub errors')
    ready = matching('ready')
    workers = {event['id']: event['pid'] for event in ready}
    require(len(ready) == 3 and set(workers) == {'producer', 'printer', 'aggregate'}
            and len(set(workers.values())) == 3, 'expected three distinct ready workers')
    readers = {name: workers[name] for name in ('printer', 'aggregate')}
    published = matching('published')
    require(len(published) == 1 and published[0]['pid'] == workers['producer'],
            'expected one producer publication')
    publication = published[0]
    mapped = each_reader('mapped')
    released = each_reader('released')
    for key in ('layer', 'version', 'dev', 'ino', 'size'):
        require(all(event[key] == publication[key] for event in mapped.values()),
                f'publication mappings differ in {key}')
    for event in released.values():
        require(all(event[key] == publication[key] for key in ('layer', 'version')),
                'a reader released the wrong version')
    complete = matching('complete')
    require(len(complete) == 1 and complete[0]['from'] == 'aggregate'
            and complete[0]['payload'] == 'sample|passes:2', 'incorrect consumer results')

    stamp = 'monotonic_ns'
    begin = publication[stamp]
    require(begin <= mapped['aggregate'][stamp] <= released['printer'][stamp]
            < released['aggregate'][stamp] <= complete[0][stamp],
            'the printer did not finish while the aggregator held its mapping')
    lag = {}
    for name in readers:
        require(begin <= mapped[name][stamp] <= released[name][stamp], f'invalid {name} timing')
        lag[name] = {'mapped_ns': mapped[name][stamp] - begin,
                     'released_ns': released[name][stamp] - begin}
    reaped = matching('reaped')
    require(len(reaped) == 3 and {event['pid'] for event in reaped} == set(workers.values())
            and all(event['status'] == 0 and event['pins_reclaimed'] == 0 for event in reaped),
            'unclean worker exit or unreleased publication pin')
    state = json.loads((hub / 'catalog.json').read_text())['state']
    require(state['status'] == 'stopped' and not state['live'] and not state['publications'],
            'stopped hub retained a live binding or publication')
    return {'result': complete[0]['payload'], 'layer': publication['layer'],
            'version': publication['version'], 'bytes': publication['size'], 'reader_lag': lag}


def verify_denied(binary, root, base):
    for entry in sorted(root.parent.glob('fanout*.edict')):
        shutil.copyfile(entry, base / entry.name)
    copied = base / root.name
    route = '{"from":"producer","to":"aggregate","op":"sample","publication":true}'
    src = copied.read_text()
    require(src.count(route) == 1, 'missing aggregate grant in fixture')
    copied.write_text(src.replace(route, route.replace(',"publication":true', '')))
    code, stderr, events, _ = run(binary, copied, base)
    require(code == 1 and any(event['kind'] == 'error' and event.get('payload') == 'denied'
                              for event in events), f'partial authorization was not denied: {stderr}')
    require(not any(event['kind'] in {'published', 'mapped', 'released'} for event in events),
            'a partially authorized fan-out was delivered')


def main():
    root = Path(__file__).resolve().with_name('fanout.edict')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path,
                        default=root.parents[2] / 'build' / 'edict' / 'edict')
    args = parser.parse_args()
    binary = args.binary.resolve()
    with tempfile.TemporaryDirectory(prefix='edict-fanout-') as directory:
        base = Path(directory)
        code, stderr, events, hub = run(binary, root, base)
        require(code == 0, f'fan-out failed (exit {code}): {stderr}\n{json.dumps(events)}')
        result = verify(events, hub)
        denied = base / 'denied'
        denied.mkdir()
        verify_denied(binary, root, denied)
        print(json.dumps(result, sort_keys=True))


if __name__ == '__main__':
    main()
