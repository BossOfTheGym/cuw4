#!/usr/bin/env python3
"""Compares the memory of several builds of cuw4 with each other and with glibc. MiB, medians over the seeds, the range follows.

usage: memory.py -b <build>/benchmarks/bench_memory [-n seeds] -l name=library[:config] ... -s scenario:live-MiB ...
    library      `glibc` alone is a library too
    columns      peak, at the end, after trim, after all objects are freed, after the second trim
"""

import argparse
import json
import os
import statistics
import subprocess

KEYS = ["peak_rss", "final_rss", "final_trimmed", "empty_rss", "empty_trimmed"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-b", "--bench", required=True)
    parser.add_argument("-n", type=int, default=5, dest="seeds")
    parser.add_argument("-l", nargs="+", required=True, dest="libraries")
    parser.add_argument("-s", nargs="+", required=True, dest="scenarios")
    args = parser.parse_args()

    for case in args.scenarios:
        scenario, live = case.split(":")
        for library in args.libraries:
            name, _, path = library.partition("=")
            path, _, config = path.partition(":")
            env = {key: value for key, value in os.environ.items() if key != "CUW4_CONFIG"}
            if config:
                env["CUW4_CONFIG"] = os.path.abspath(config)
            runs = []
            for seed in range(args.seeds):
                command = [args.bench, "cuw4" if path else name, os.path.abspath(path) if path else "-", scenario, live, str(seed)]
                result = subprocess.run(command, capture_output=True, text=True, env=env)
                if result.returncode:
                    print("failed:", name, scenario, seed, result.returncode, result.stdout[-200:], result.stderr[-200:])
                else:
                    runs.append(json.loads(result.stdout))
            if runs:
                columns = [[run[key] / 2**20 for run in runs] for key in KEYS]
                text = "".join(f"{statistics.median(c):8.1f} ({min(c):.1f}-{max(c):.1f})" for c in columns)
                print(f"{scenario:<20} {live:>4} {name:<10}{text}", flush=True)


if __name__ == "__main__":
    main()
