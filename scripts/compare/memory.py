#!/usr/bin/env python3
"""Memory of cuw4 in MiB for several configs: peak, final, after trim, all freed, all freed and trimmed. Medians and the spread of the peak.
usage: BENCH_DIR=<build>/benchmarks memory.py [-n rounds] [-l live MiB] -s scenario,... name=library[:config] ..."""
import argparse, json, os, statistics, subprocess
p = argparse.ArgumentParser()
p.add_argument('-n', type=int, default=3); p.add_argument('-l', type=int, default=64)
p.add_argument('-s', required=True); p.add_argument('libs', nargs='+')
a = p.parse_args()
bench = os.path.join(os.environ['BENCH_DIR'], 'bench_memory')
keys = ['peak_rss', 'final_rss', 'final_trimmed', 'empty_rss', 'empty_trimmed']
for scenario in a.s.split(','):
    for lib in a.libs:
        name, path = lib.split('=', 1)
        path, _, conf = path.partition(':')
        env = {k: v for k, v in os.environ.items() if k != 'CUW4_CONFIG'}
        if conf: env['CUW4_CONFIG'] = os.path.abspath(conf)
        runs = []
        for _ in range(a.n):
            r = subprocess.run([bench, 'cuw4', os.path.abspath(path), scenario, str(a.l)], env=env, capture_output=True, text=True)
            if r.returncode or r.stderr: print('failed', r.returncode, r.stderr[-200:])
            else: runs.append(json.loads(r.stdout))
        if runs:
            peaks = [r['peak_rss'] / 2**20 for r in runs]
            print('%-22s %-14s' % (scenario, name) + ''.join('%9.1f' % (statistics.median(r[k] for r in runs) / 2**20) for k in keys)
                + '   peak %.1f - %.1f' % (min(peaks), max(peaks)), flush=True)
