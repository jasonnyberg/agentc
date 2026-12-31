#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Linux Root1/Edict platform baselines. Standard library only; emits JSON."""
import argparse
import collections
import json
import math
import os
from pathlib import Path
import platform
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time


PAYLOAD = 'ABCDEFGHIJKLMNOP'
BATCH = 256 * 1024
CASES = ('relay', 'ring8', 'rpc', 'mapped', 'slow')
COMMON = '''
[ {"action":"fail"} @out event.payload @out.payload out ] @on.error
[ {"action":"none"} ] @on.stop
[ {"action":"complete","payload":"shutdown"} ] @on.reader_joined
'''
ROOT = '''
[ {"action":"start"} ] @on.ready
[ {"shutdown":"yes"} overlay.new! event.payload overlay.has! test &
    {"action":"stop"} | {"action":"none"} ] @on.complete
[ {"action":"fail"} ] @on.exit
'''


def require(condition, diagnostic):
    if not condition:
        raise RuntimeError(diagnostic)


def fixture(base, case, total):
    """One action per turn. No benchmark opcodes, external data or per-turn client."""
    services, routes = [], []

    def worker(name, source):
        entry = name + '.edict'
        (base / entry).write_text(source + COMMON)
        services.append(dict(id=name, entry=entry))

    def route(src, dst, **flags):
        routes.append({'from': src, 'to': dst, 'op': 'step', **flags})

    # Correlation numbers start at one in every fresh directory. A ring has
    # one token per initiator. Each of the last N receives retires one token.
    tokens = 8 if case == 'ring8' else 1
    final = {str(i): 'yes' for i in range(total - tokens + 1, total + 1)}
    if case in ('relay', 'ring8', 'rpc'):
        for i in range(max(tokens, 2)):
            name = f'w{i}'
            if case == 'rpc' and i == 1:
                worker(name, '''
[ {"action":"none"} ] @on.start
[ {"action":"reply"} @out event.payload @out.payload out ] @on.message
''')
                continue
            dst = f'w{(i + 1) % max(tokens, 2)}'
            route(name, dst, reply=case == 'rpc')
            send = json.dumps(dict(action='send', to=dst, op='step', payload=PAYLOAD))
            initial = send if i < tokens else '{"action":"none"}'
            handler = 'reply' if case == 'rpc' else 'message'
            worker(name, f'''
{json.dumps(final)} overlay.new! @last
[ {initial} ] @on.start
[ last event.correlation overlay.has! test &
    {{"action":"complete"}} @out event.payload @out.payload out
  | {{"action":"send","to":"{dst}","op":"step"}} @out event.payload @out.payload out ] @on.{handler}
''')
    else:
        # A request and its publication each use one new correlation.
        route('w0', 'w1')
        route('w1', 'w0', publication=True)
        worker('w1', f'''
[ {{"action":"none"}} ] @on.start
[ {{"action":"publish","op":"step","to":"w0","payload":"{PAYLOAD}","repeat":"{BATCH // len(PAYLOAD)}"}} ] @on.message
''')
        # Keep the mapping pinned for additional local VM work in the slow
        # case. The native handler permits at most sixteen slices per turn.
        slices = 16 if case == 'slow' else 1
        offsets = [str(BATCH - 4096 * i) for i in range(slices, 0, -1)]
        steps = dict(zip(offsets, offsets[1:]))
        steps['end'] = 'end'
        worker('w0', f'''
{{"{2 * total}":"yes"}} overlay.new! @last
{json.dumps(steps)} overlay.new! @steps
{{"action":"send","to":"w1","op":"step"}} @request
[ request ] @on.start
[ @position workspace < position /@offset > /
  {{"action":"slice","length":"4096"}} @out
  position @out.offset event.view @out.view out ] @word.read
[ word.read("{offsets[0]}") ] @on.publication
[ steps workspace.offset overlay.has! test &
    steps workspace.offset overlay.get! word.read!
  | {{"action":"release"}} @out event.view @out.view out ] @on.slice
[ last event.view overlay.has! test &
    {{"action":"complete","payload":"mapped"}} | request ] @on.released
''')
    topology = dict(services=services, routes=routes,
                    readers=[{'id': 'finish', 'from': 'w0', 'op': 'end'}])
    (base / 'root.edict').write_text('[' + json.dumps(topology) + '] from_json! @topology\n' + ROOT)
    return len(services), tokens


def resources(pids):
    fds = rss = pss = supervisor = 0
    for pid in pids:
        path = Path('/proc') / str(pid)
        fds += len(os.listdir(path / 'fd'))
        for line in (path / 'smaps_rollup').read_text().splitlines():
            if line.startswith('Rss:'):
                rss += int(line.split()[1])
            elif line.startswith('Pss:'):
                pss += int(line.split()[1])
                if pid == pids[0]:
                    supervisor = int(line.split()[1])
    return dict(fds=fds, rss_kib=rss, pss_kib=pss, supervisor_pss_kib=supervisor,
                workers_pss_kib=pss - supervisor)


def idle_sample(pids, seconds):
    def counters():
        cpu = slices = 0
        threads = set()
        for pid in pids:
            for task in (Path('/proc') / str(pid) / 'task').iterdir():
                ns, _, runs = map(int, (task / 'schedstat').read_text().split())
                cpu += ns
                slices += runs
                threads.add(task.name)
        return time.monotonic_ns(), cpu, slices, threads

    time.sleep(.05)  # finish the last callback and return to blocking waits
    begin, cpu, runs, threads = counters()
    time.sleep(seconds)
    end, cpu2, runs2, threads2 = counters()
    require(threads2 == threads, 'task set changed while idle')
    return dict(idle_seconds=(end - begin) / 1e9, idle_cpu_ms=(cpu2 - cpu) / 1e6,
                idle_cpu_pct=100 * (cpu2 - cpu) / (end - begin), idle_schedules=runs2 - runs)


def finish(hub, epoch):
    # The private controller is used once, outside every measurement window.
    conn = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    conn.settimeout(4)
    directory = os.open(hub, os.O_DIRECTORY | os.O_RDONLY)
    try:
        conn.connect(f'/proc/self/fd/{directory}/control.sock')
        def send(kind, incarnation, **fields):
            packet = dict(kind=kind, version=1, epoch=epoch, incarnation=incarnation, **fields)
            conn.sendall(json.dumps(packet).encode())
        send('register', 0, id='finish')
        binding = json.loads(conn.recv(4096))['binding']
        packet, rights, _, _ = socket.recv_fds(conn, 4096, 2)
        for fd in rights:
            os.close(fd)
        welcome = json.loads(packet)
        require(len(rights) == 2 and welcome['kind'] == 'welcome' and welcome['incarnation'] == binding,
                'unexpected shutdown binding')
        send('ready', binding)
        require(conn.recv(4096) == b'', 'shutdown not acknowledged')
    finally:
        os.close(directory)
        conn.close()


def percentile(values, pct):
    return sorted(values)[math.ceil(len(values) * pct / 100) - 1]


def analyze(rows, case, warmup, count, tokens):
    groups = collections.defaultdict(list)
    sequences = collections.Counter()
    previous = 0
    for event in rows:
        kind = event['kind']
        require(event['monotonic_ns'] >= previous, 'unordered trace')
        previous = event['monotonic_ns']
        groups[kind].append(event)
        if kind == 'route':
            sequences[event['to']] += 1
            require(event['sequence'] == sequences[event['to']], 'missing or duplicate route')
            require(0 <= event['queued'] <= tokens, 'impossible queue depth')
    routes = groups['route']
    errors = groups['error']
    require(not errors, f'workload failed: {errors[:3]}')
    mapped = case in ('mapped', 'slow')
    total = warmup + count + 1  # equivalent cycle boundaries, not N events over N-1 intervals
    stride = 2 if case == 'rpc' else 1
    require(len(routes) == stride * total, f'incomplete trace: {len(routes)} routes')
    require([e['payload'] for e in groups['complete']] == ['mapped' if mapped else PAYLOAD] * tokens,
            'missing completion or wrong payload')
    starts = routes[::stride]
    for i, event in enumerate(starts):
        require(event['correlation'] == (2 * i + 1 if mapped else i + 1), 'correlation gap')
        origin = int(event['from'][1:])
        require(event['to'] == f'w{(origin + 1) % max(tokens, 2)}', 'wrong destination')
        if case == 'rpc':
            reply = routes[2 * i + 1]
            require(reply['correlation'] == event['correlation'] and reply['from'] == event['to']
                    and reply['to'] == event['from'], 'unpaired reply')
    window = starts[warmup:]
    intervals = [b['monotonic_ns'] - a['monotonic_ns'] for a, b in zip(window, window[1:])]
    duration = sum(intervals) / 1e9
    require(duration > 0 and len(intervals) == count, 'invalid timing window')
    checkpoints = window[-1]['checkpoints'] - window[0]['checkpoints']
    require(checkpoints == (2 * count if mapped else 0), 'unexpected checkpoint count')
    result = dict(samples=count, seconds=duration, checkpoints=checkpoints,
                  queue_full=sum(e['payload'] == 'would_block' for e in errors),
                  max_sampled_queue=max(e['queued'] for e in routes[warmup * stride:-stride]),
                  p50_us=percentile(intervals, 50) / 1000, p99_us=percentile(intervals, 99) / 1000)
    if not mapped:
        result.update(messages_s=count * stride / duration, payload_bytes_s=count * stride * len(PAYLOAD) / duration)
        if case == 'rpc':
            result['pairs_s'] = count / duration
        return result
    for kind in ('published', 'mapped', 'released'):
        require(len(groups[kind]) == total, f'incomplete {kind} trace')
    holds = []
    for i, (pub, view, release) in enumerate(zip(groups['published'], groups['mapped'], groups['released'])):
        require(pub['version'] == view['version'] == release['version'] == 2 * (i + 1)
                and pub['layer'] == view['layer'] == release['layer']
                and pub['size'] == view['size'] == BATCH and pub['pid'] != view['pid']
                and (pub['dev'], pub['ino']) == (view['dev'], view['ino']), 'mapping mismatch')
        require(starts[i]['monotonic_ns'] <= pub['monotonic_ns'] <= view['monotonic_ns'] <= release['monotonic_ns']
                and (i + 1 == total or release['monotonic_ns'] <= starts[i + 1]['monotonic_ns']), 'overlapping pins')
        holds.append(release['monotonic_ns'] - view['monotonic_ns'])
    result.update(batches_s=count / duration, payload_bytes_s=count * BATCH / duration,
                  peak_pinned_bytes=max(e['size'] for e in groups['mapped']),
                  mapped_to_release_p50_us=percentile(holds[warmup:-1], 50) / 1000)
    return result


def trial(binary, case, warmup, count, idle, timeout, rewrite_off=False):
    with tempfile.TemporaryDirectory(prefix='root1-perf-') as tmp:
        base = Path(tmp)
        hub = base / 'hub'
        workers, tokens = fixture(base, case, warmup + count + 1)
        if rewrite_off:
            for entry in base.glob('*.edict'):
                entry.write_text("'off rewrite_mode! /\n" + entry.read_text())
        with (base / 'events').open('wb') as log, (base / 'events').open('rb') as stream:
            start = time.monotonic_ns()
            process = subprocess.Popen([binary, '--hub', hub, base / 'root.edict'], stdout=log,
                                       start_new_session=True, env=dict(os.environ, AGENTC_HUB_TIMING='1'))
            try:
                rows, pids = [], [process.pid]
                completed = cycles = 0
                memory = {}
                deadline = start + timeout * 1e9
                while completed < tokens:
                    if time.monotonic_ns() >= deadline:
                        raise TimeoutError(f'{case} timed out; last events: {rows[-2:]}')
                    pos = stream.tell()
                    line = stream.readline()
                    if not line.endswith(b'\n'):
                        stream.seek(pos)
                        require(process.poll() is None, f'{case} exited before completion: {rows[-2:]}')
                        time.sleep(.002)
                        continue
                    row = json.loads(line)
                    rows.append(row)
                    if row['kind'] == 'ready':
                        pids.append(row['pid'])
                        ready_ns = row['monotonic_ns']
                    if row['kind'] == 'listening':
                        require(len(set(pids)) == workers + 1, 'missing worker')
                        memory['start'] = resources(pids)
                        epoch = row['epoch']
                    if row['kind'] == 'route' and (case != 'rpc' or row['from'] == 'w0'):
                        cycles += 1
                        if cycles == warmup:
                            memory['warm'] = resources(pids)
                        if cycles == warmup + max(1, count // 2):
                            memory['middle'] = resources(pids)
                    if row['kind'] == 'complete':
                        completed += 1
                require('start' in memory, 'missing listening barrier')
                result = analyze(rows, case, warmup, count, tokens)
                before = memory['start']
                after = memory['end'] = resources(pids)
                result.update(ready_ms=(ready_ns - start) / 1e6, fds_after=after['fds'],
                              fd_delta=after['fds'] - before['fds'], rss_kib=after['rss_kib'],
                              pss_kib=after['pss_kib'], pss_delta_kib=after['pss_kib'] - before['pss_kib'])
                result.update(idle_sample(pids, idle))
                result['memory'] = memory
                finish(hub, epoch)
                require(process.wait(timeout=5) == 0, 'unclean supervisor shutdown')
                tail = [json.loads(line) for line in stream]
                reaped = [e for e in tail if e['kind'] == 'reaped']
                require(len(reaped) == workers and {e['pid'] for e in reaped} == set(pids[1:])
                        and all(e['status'] == 0 and not e['pins_reclaimed'] for e in reaped),
                        'unclean worker shutdown or leaked pin')
                state = json.loads((hub / 'catalog.json').read_text())['state']
                require(state['status'] == 'stopped' and not state['live'] and not state['owners']
                        and not state['publications'] and not (hub / 'control.sock').exists(), 'unclean catalog')
                return result
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=Path('build-release/edict/edict'))
    parser.add_argument('--output', type=Path, help='write JSON to a new file instead of stdout')
    parser.add_argument('--runs', type=int, default=3)
    parser.add_argument('--messages', type=int, default=2000, help='measured messages or RPC pairs per trial')
    parser.add_argument('--batches', type=int, default=100)
    parser.add_argument('--idle', type=float, default=1.0, help='seconds idle per trial')
    parser.add_argument('--timeout', type=int, default=60, help='workload timeout per trial in seconds')
    parser.add_argument('--cases', nargs='+', choices=CASES, default=CASES)
    parser.add_argument('--rewrite-off', action='store_true', help='disable rewriting in all fixture VMs')
    args = parser.parse_args()
    if min(args.runs, args.batches, args.timeout) < 1 or args.messages < 8 or not 0 < args.idle <= 60:
        parser.error('use positive counts, >=8 messages, and 0 < idle <= 60')
    if args.output and args.output.exists():
        parser.error('output already exists')
    out = dict(binary=str(args.binary), kernel=platform.release(), machine=platform.machine(),
               cpu=next((x.split(':', 1)[1].strip() for x in Path('/proc/cpuinfo').read_text().splitlines()
                         if x.startswith('model name')), 'unknown'), inline_bytes=len(PAYLOAD), batch_bytes=BATCH,
               rewrite_mode='off' if args.rewrite_off else 'auto', trials={}, medians={})
    for case in args.cases:
        mapped = case in ('mapped', 'slow')
        count, warmup = (args.batches, 5) if mapped else (args.messages, 100)
        trials = [trial(args.binary.resolve(), case, warmup, count, args.idle, args.timeout, args.rewrite_off)
                  for _ in range(args.runs)]
        out['trials'][case] = trials
        out['medians'][case] = {k: statistics.median(t[k] for t in trials) for k in trials[0] if k != 'memory'}
        print(case, json.dumps(out['medians'][case], sort_keys=True), file=sys.stderr)
    document = json.dumps(out, indent=2, sort_keys=True)
    if args.output:
        with args.output.open('x') as dest:
            print(document, file=dest)
    else:
        print(document)


if __name__ == '__main__':
    main()
