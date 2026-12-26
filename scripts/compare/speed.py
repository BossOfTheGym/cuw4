#!/usr/bin/env python3
"""Alternating runs of libraries or configs of cuw4: ns, cycles:u and instructions:u per object, medians and ratios to the first one.
usage: BENCH_DIR=<build>/benchmarks speed.py [-n rounds] [-t threads] [-m ms] [-c cpus] -s scenario,... name=library[:config] ...
Counters cover the time after the warm-up. Meaningful per object only if all threads do the same work."""
import argparse, json, os, statistics, subprocess, random
p = argparse.ArgumentParser()
p.add_argument('-n', type=int, default=7); p.add_argument('-t', type=int, default=1)
p.add_argument('-m', type=int, default=1500); p.add_argument('-c', default=None)
p.add_argument('-s', required=True); p.add_argument('libs', nargs='+')
a = p.parse_args()
bench = os.path.join(os.environ['BENCH_DIR'], 'bench_speed')
libs = []
for lib in a.libs:
    name, path = lib.split('=', 1)
    path, _, conf = path.partition(':')
    libs.append((name, os.path.abspath(path), os.path.abspath(conf) if conf else None))
cpus = a.c or ','.join(str(i) for i in range(a.t))
print('%-22s' % 'scenario' + ''.join('| %-32s' % (n + ': ns, cycles, instr') for n, _, _ in libs))
for scenario in a.s.split(','):
    data = {n: [] for n, _, _ in libs}
    for _ in range(a.n):
        for name, path, conf in random.sample(libs, len(libs)):
            env = {k: v for k, v in os.environ.items() if k != 'CUW4_CONFIG'}
            if conf: env['CUW4_CONFIG'] = conf
            r = subprocess.run(['perf', 'stat', '-x,', '-D', str(int(a.m * 0.6)), '-e', 'instructions:u,cycles:u,task-clock',
                bench, 'cuw4', path, scenario, str(a.t), str(a.m), cpus], env=env, capture_output=True, text=True)
            try:
                ns = json.loads(r.stdout)['ns']
            except Exception:
                print('failed', name, scenario, r.stderr[-300:]); continue
            c = {}
            for line in r.stderr.splitlines():
                f = line.split(',')
                if len(f) > 3 and f[2]: c[f[2].split(':')[0]] = float(f[0])
            clock = c['task-clock'] * 1e6 # it is in ms
            data[name].append((ns, c['cycles'] / clock * ns, c['instructions'] / clock * ns))
    med = {n: [statistics.median(x) for x in zip(*v)] for n, v in data.items() if v}
    base = med[libs[0][0]]
    print('%-22s' % scenario + ''.join('| %9.1f %9.1f %10.1f ' % tuple(med[n]) for n, _, _ in libs)
        + ' ratio ' + '; '.join(n + ' ' + ' '.join('%.3f' % (x / y) for x, y in zip(med[n], base)) for n, _, _ in libs[1:])
        + '; least cycles ' + ' '.join('%.1f' % min(x[1] for x in data[n]) for n, _, _ in libs), flush=True)
