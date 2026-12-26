#!/usr/bin/env python3
"""Profiles one scenario of the benchmarks with perf. What the numbers mean and what to look for: docs/perf-protocol.md

usage: perf.py [options] <what> <scenario> <threads>

what:
    counters    instructions, cycles, fills of L1 by source, misses of the tlb: per object
    hot         functions
    code        lines of the source, --dso to look at one library only
    asm         instructions of the function --symbol
    threads     functions of every thread separately
    lines       cachelines that several threads use, by the time spent on waiting for them (sudo)
    touched     how much memory every thread walks over (sudo)

Build with -DCUW4_BUILD_BENCHMARKS=ON -DCUW4_ENABLE_CHECKS=OFF -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-g
Every command of perf is printed. Only perf runs as root, the benchmark never does. The output of perf stays in <build>/perf.data.
"""

import argparse
import collections
import json
import os
import re
import shlex
import statistics
import subprocess
import time

# not more than 5 at once, otherwise perf measures them by turns
COUNTERS = [
    ["instructions:u", "cycles:u", "branch-misses:u"],
    ["ls_any_fills_from_sys.lcl_l2:u", "ls_any_fills_from_sys.int_cache:u", "ls_any_fills_from_sys.ext_cache_local:u",
     "ls_any_fills_from_sys.mem_io_local:u"],
    ["l2_pf_miss_l2_hit_l3:u", "l2_pf_miss_l2_l3:u", "l1_dtlb_misses:u", "l2_dtlb_misses:u"],
]
WARM_UP = 2.2  # seconds, a half of the time of the benchmark and a bit more


def parse_arguments():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("what", choices=["counters", "hot", "code", "asm", "threads", "lines", "touched"])
    parser.add_argument("scenario")
    parser.add_argument("threads", type=int)
    parser.add_argument("-b", "--build", default="build")
    parser.add_argument("-a", "--allocator", default="cuw4", help="cuw4, cuw4-categories, glibc, tcmalloc, tbbmalloc")
    parser.add_argument("-l", "--library", help="file of the allocator, that of the build by default")
    parser.add_argument("-c", "--config", help="config of cuw4")
    parser.add_argument("--cpus", help="0,1,2: thread i runs on the cpu number i. The first ones by default")
    parser.add_argument("--dso", help="for `code`: only this library, e.g. libcuw4.so.0.1.0")
    parser.add_argument("--symbol", help="for `asm`: name of the function exactly as `hot` prints it")
    parser.add_argument("--kernel", action="store_true", help="for `hot`: the kernel too (sudo)")
    parser.add_argument("-n", type=int, default=15, help="lines to print")
    return parser.parse_args()


def run(command, **options):
    print("$", shlex.join(command), flush=True)
    return subprocess.run(command, capture_output=True, text=True, **options)


def start(args):
    library = args.library or (f"{args.build}/cuw4/libcuw4.so" if args.allocator.startswith("cuw4") else "-")
    cpus = args.cpus or ",".join(map(str, range(args.threads)))
    env = {key: value for key, value in os.environ.items() if key != "CUW4_CONFIG"}
    if args.config:
        env["CUW4_CONFIG"] = os.path.abspath(args.config)
    command = ["systemd-run", "--user", "--scope", "-q", "-p", "MemoryMax=9G", "-p", "MemorySwapMax=0", "-p", "OOMPolicy=continue",
               f"{args.build}/benchmarks/bench_speed", args.allocator, library, args.scenario, str(args.threads), "4000", cpus]
    print("$", shlex.join(command), "&", flush=True)
    process = subprocess.Popen(command, stdout=subprocess.PIPE, text=True, env=env)
    time.sleep(WARM_UP)
    return process


def finish(process):
    ns = json.loads(process.communicate()[0])["ns"]
    print(f"{ns} ns per object", flush=True)
    return ns


def target(args, process):
    # threads of this scenario are too short-lived to attach to them
    if args.scenario == "thread-churn":
        return ["-a", "-C", args.cpus or f"0-{args.threads - 1}"]
    return ["-p", str(process.pid)]


def record(args, event, frequency, extra=(), sudo=False):
    process = start(args)
    where = target(args, process)
    prefix = ["sudo"] if sudo or "-a" in where else []
    data = f"{args.build}/perf.data"
    result = run([*prefix, "perf", "record", "-q", "-e", event, "-F", str(frequency), *extra, *where, "-o", data, "--", "sleep", "1.5"])
    if result.returncode:
        raise SystemExit(result.stderr)
    if prefix:
        run(["sudo", "chown", f"{os.getuid()}:{os.getgid()}", data])
    finish(process)
    return data


def print_report(command, count, pattern=r"\s+\d+\.\d+%"):
    lines = [line.rstrip() for line in run(command).stdout.splitlines() if re.match(pattern, line)]
    for line in lines[:count]:
        print(re.sub(r"\s+-\s+-\s*$", "", line)[:170])


def show_counters(args):
    process = start(args)
    where = target(args, process)
    values = {}
    for events in COUNTERS:
        prefix = ["sudo"] if "-a" in where else []
        result = run([*prefix, "perf", "stat", "-x,", "-e", ",".join(events + ["duration_time"]), *where, "--", "sleep", "0.5"])
        fields = [line.split(",") for line in result.stderr.splitlines()]
        counted = {f[2]: float(f[0]) for f in fields if len(f) > 3 and re.fullmatch(r"[\d.]+", f[0])}
        if len(counted) <= len(events):
            raise SystemExit(result.stderr)
        seconds = counted.pop("duration_time") / 1e9
        values.update({name: value / seconds for name, value in counted.items()})
    ns = finish(process)
    # only a half of the threads allocates in small-pipe
    allocating = args.threads // 2 if args.scenario == "small-pipe" else args.threads
    objects = allocating / ns * 1e9
    for name, value in values.items():
        print(f"{value / objects:12.3f}  {name}")
    lines = values["ls_any_fills_from_sys.mem_io_local:u"] + values["l2_pf_miss_l2_l3:u"]
    print(f"{lines / objects:12.3f}  lines from memory, {lines * 64 / 1e9:.1f} GB/s for all threads")
    if args.scenario == "small-fan-out":
        print("small-fan-out: the time is a sum over both sides, so numbers per object are wrong, only their ratios are not")


def show_threads(args):
    data = record(args, "cycles:u", 5000)
    threads = collections.defaultdict(collections.Counter)
    for line in run(["perf", "script", "-i", data, "-F", "tid,ip,sym"]).stdout.splitlines():
        fields = line.split(maxsplit=2)
        if len(fields) == 3:
            threads[fields[0]][fields[2]] += 1
    for thread, symbols in sorted(threads.items()):
        total = sum(symbols.values())
        print(f"thread {thread}, {total} samples")
        for symbol, count in symbols.most_common(6):
            if count > total * 0.02:
                print(f"  {100 * count / total:5.1f}%  {symbol[:140]}")


# yields thread, address, latency in cycles, place in the source
def ibs_samples(args, fields):
    data = record(args, "ibs_op//", 9000, ["-d", "-W"], sudo=True)
    sample = None
    for line in run(["perf", "script", "-i", data, "-F", fields]).stdout.splitlines():
        match = re.match(r"\s*(\d+)\s+([0-9a-f]+)\s+(\d+)\s+[0-9a-f]+", line)
        if match:
            if sample:
                yield *sample, ""
            sample = match[1], int(match[2], 16), int(match[3])
        elif sample and line.strip():
            yield *sample, line.strip().split("/")[-1]
            sample = None


def show_lines(args):
    class Line:
        def __init__(self):
            self.samples, self.latency, self.threads, self.code = 0, 0, set(), collections.Counter()

    lines = collections.defaultdict(Line)
    for thread, address, latency, code in ibs_samples(args, "tid,addr,weight,ip,srcline"):
        if 0 < address < 1 << 47:
            line = lines[address >> 6]
            line.samples += 1
            line.latency += latency
            line.threads.add(thread)
            line.code[f"{code} +{address & 63}"] += latency
    total = sum(line.latency for line in lines.values()) or 1
    shared = sum(line.latency for line in lines.values() if len(line.threads) > 1)
    print(f"{100 * shared / total:.1f}% of the latency is on lines that several threads use")
    for address, line in sorted(lines.items(), key=lambda item: -item[1].latency)[:args.n]:
        code = ", ".join(f"{place} {100 * latency / total:.1f}%" for place, latency in line.code.most_common(3))
        print(f"  {address << 6:x}  {100 * line.latency / total:5.1f}%  {len(line.threads):2} threads  {line.samples:4} samples  {code}")


def show_touched(args):
    blocks = collections.defaultdict(set)
    for thread, address, _, _ in ibs_samples(args, "tid,addr,weight,ip"):
        if 0 < address < 1 << 47:
            blocks[thread].add(address >> 18)
    sizes = sorted(len(b) / 4 for b in blocks.values())
    print(f"MiB per thread, counted in blocks of 256 KiB: median {statistics.median(sizes)}, from {sizes[0]} to {sizes[-1]}")


def main():
    args = parse_arguments()
    if args.what == "counters":
        show_counters(args)
    elif args.what == "hot":
        data = record(args, "cycles" if args.kernel else "cycles:u", 3000, sudo=args.kernel)
        print_report([*(["sudo"] if args.kernel else []), "perf", "report", *(["-f"] if args.kernel else []), "-i", data, "--stdio", "--sort", "dso,symbol"], args.n)
    elif args.what == "code":
        data = record(args, "cycles:u", 3000)
        print_report(["perf", "report", "-i", data, "--stdio", "--sort", "srcline", *(["--dsos", args.dso] if args.dso else [])], args.n)
    elif args.what == "asm":
        if not args.symbol:
            raise SystemExit("--symbol is needed")
        data = record(args, "cycles:u", 5000)
        print_report(["perf", "annotate", "-i", data, "--stdio", "-s", args.symbol], 1000, r"\s+(?!0\.0)\d+\.\d+\s+:")
    elif args.what == "threads":
        show_threads(args)
    elif args.what == "lines":
        show_lines(args)
    else:
        show_touched(args)


if __name__ == "__main__":
    main()
