#!/usr/bin/env python3
"""Compares the speed of several builds of cuw4 with each other and with other allocators.

One file of a library can be 5 % slower than its own copy in every run, probably because of its physical pages. So every library is
measured with several copies of its file, runs go in random order, the result is the median over copies of their medians.

usage: cmp.py -b <build>/benchmarks/bench_speed [-n rounds] [-k copies] [-m ms] [--counters] -l name=library[:config][@adapter] ... -s scenario:threads:cpus ...
    library      glibc is a library too, tcmalloc and tbbmalloc are found by the name: tcmalloc=/usr/lib/libtcmalloc_minimal.so.4
    adapter      how the library is used, see benchmarks/adapters.hpp: short=libcuw4.so@cuw4-short-term. By default the name tells it
    cpus         0,1,2 or 0-5, thread i takes the cpu number i. Name them: it matters if threads share one L3
    --counters   also cycles and instructions of the program per object, only for scenarios where all threads do the same work
"""

import argparse
import json
import os
import random
import shutil
import statistics
import subprocess
import tempfile


def cpu_list(text):
    cpus = []
    for part in text.split(","):
        first, _, last = part.partition("-")
        cpus += range(int(first), int(last or first) + 1)
    return ",".join(map(str, cpus))


def run(args, library, scenario, threads, cpus):
    name, copy, config, adapter = library
    allocator = adapter or (name if name in ("glibc", "tcmalloc", "tbbmalloc") else "cuw4")
    env = {key: value for key, value in os.environ.items() if key != "CUW4_CONFIG"}
    if config:
        env["CUW4_CONFIG"] = os.path.abspath(config)
    command = [args.bench, allocator, copy, scenario, threads, str(args.ms), cpus]
    if args.counters:
        # the warm-up takes a half of the given time
        command = ["perf", "stat", "-x,", "-D", str(int(args.ms * 0.6)), "-e", "cycles:u,instructions:u,task-clock"] + command
    result = subprocess.run(command, capture_output=True, text=True, env=env)
    try:
        ns = json.loads(result.stdout)["ns"]
    except (ValueError, KeyError):
        print("failed:", name, scenario, result.returncode, result.stdout[-200:], result.stderr[-300:])
        return None
    if not args.counters:
        return [ns]
    fields = [line.split(",") for line in result.stderr.splitlines()]
    counters = {f[2].partition(":")[0]: float(f[0]) for f in fields if len(f) > 3 and f[2]}
    objects = counters["task-clock"] * 1e6 / ns
    return [ns, counters["cycles"] / objects, counters["instructions"] / objects]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-b", "--bench", required=True)
    parser.add_argument("-n", type=int, default=3, dest="rounds")
    parser.add_argument("-k", type=int, default=3, dest="copies")
    parser.add_argument("-m", type=int, default=700, dest="ms")
    parser.add_argument("--counters", action="store_true")
    parser.add_argument("-l", nargs="+", required=True, dest="libraries")
    parser.add_argument("-s", nargs="+", required=True, dest="scenarios")
    args = parser.parse_args()

    # not in /tmp: pages of a tmpfs differ from pages of a usual file
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(args.bench))) as directory:
        libraries = {}
        for library in args.libraries:
            name, _, path = library.partition("=")
            path, _, adapter = path.partition("@")
            path, _, config = path.partition(":")
            copies = [f"{directory}/{name}-{i}.so" for i in range(args.copies)] if path else ["-"]
            for copy in copies if path else []:
                shutil.copy(path, copy)
            libraries[name] = [(name, copy, config, adapter) for copy in copies]

        for case in args.scenarios:
            scenario, threads, cpus = case.split(":")
            results = {library: [] for copies in libraries.values() for library in copies}
            for _ in range(args.rounds):
                # as many runs of an allocator without a file as of the others
                runs = [library for copies in libraries.values() for library in (copies * args.copies)[:args.copies]]
                for library in random.sample(runs, len(runs)):
                    if result := run(args, library, scenario, threads, cpu_list(cpus)):
                        results[library].append(result)
            text = f"{scenario:<16} {threads:>2} threads on {cpus:<10}"
            first = None
            for name, copies in libraries.items():
                runs = [results[library] for library in copies if results[library]]
                if not runs:
                    continue
                medians = [statistics.median(map(statistics.median, columns)) for columns in zip(*[zip(*r) for r in runs])]
                ns = [result[0] for r in runs for result in r]
                first = first or medians[0]
                text += f" | {name} {medians[0]:.1f} ({min(ns):.1f}-{max(ns):.1f}) x{medians[0] / first:.3f}"
                if args.counters:
                    text += f", {medians[1]:.0f} cycles, {medians[2]:.0f} instructions"
            print(text, flush=True)


if __name__ == "__main__":
    main()
