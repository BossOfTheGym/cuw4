#!/usr/bin/env python3
"""Builds cuw4 and the benchmarks, runs them for several allocators and prints markdown tables.

Every measurement is made by a fresh process and is repeated. Allocators take turns in random order inside of every repetition, so
changes of the state of the machine affect all of them equally. A table has medians, followed by the minimum and the maximum in
brackets if they differ from the median by more than 2 %. What could not be measured is listed below the table.

Columns:
  cuw4          release build without debug checks (CUW4_ENABLE_CHECKS=OFF)
  cuw4+checks   release build with debug checks, this is the default of the project
  cuw4+cat      cuw4 with categories short_term and long_term, only in scenarios that know the lifetimes: in others it is equal to cuw4
  cuw3, cuw3+checks   the same for cuw3 (CUW3_DISABLE_GENERAL_CHECKS), only if the path to its sources is given
  glibc, tcmalloc, tbbmalloc   as installed in the system
"""

import argparse
import datetime
import json
import os
import platform
import random
import re
import signal
import statistics
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MIB = 1 << 20
MODES = {
    # duration of one speed measurement, repetitions and live MiB of memory scenarios
    "quick": {"duration": 40, "speed_repeat": 3, "memory_repeat": 2, "live": 32},
    "full": {"duration": 500, "speed_repeat": 10, "memory_repeat": 5, "live": 64},
}
MEMORY_COLUMNS = {
    "peak_live": "peak live",
    "peak_rss": "peak rss",
    "ratio": "peak rss / live",
    "final_live": "final live",
    "final_rss": "final rss",
    "final_trimmed": "after trim",
    "empty_rss": "all freed",
    "empty_trimmed": "all freed, after trim",
}


@dataclass
class Column:
    title: str
    adapter: str
    library: Path | str = "-"
    environment: dict = field(default_factory=dict)
    version: str = ""


@dataclass
class Cell:
    results: list = field(default_factory=list)
    failures: list = field(default_factory=list)


def output(*command):
    return subprocess.run(command, capture_output=True, text=True).stdout.strip()


def read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return "unknown"


def physical_cores_first():
    """Cpus available to the process, the second thread of a core goes after the first threads of all cores."""
    def order(cpu):
        siblings = re.findall(r"\d+", read(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")) or [str(cpu)]
        return siblings.index(str(cpu)) if str(cpu) in siblings else 0, cpu

    return sorted(os.sched_getaffinity(0), key=order)


def build(source, directory, *options):
    log = directory.with_name(directory.name + ".log")
    directory.mkdir(parents=True, exist_ok=True)
    configure = ["cmake", "-S", str(source), "-B", str(directory), "-DCMAKE_BUILD_TYPE=Release", *options]
    with open(log, "w") as file:
        for command in configure, ["cmake", "--build", str(directory), "-j", str(ARGS.jobs)]:
            if subprocess.run(command, stdout=file, stderr=file).returncode:
                sys.exit(f"build has failed, see {log}")


def describe_build(directory):
    cache = dict(re.findall(r"^(CMAKE_CXX_\w+):\w+=(.*)$", read(directory / "CMakeCache.txt"), re.M))
    compiler = output(cache["CMAKE_CXX_COMPILER"], "--version").splitlines()[0]
    return f"{compiler}, {cache.get('CMAKE_CXX_FLAGS', '')} {cache['CMAKE_CXX_FLAGS_RELEASE']}".replace(",  ", ", ")


def describe_source(directory):
    return output("git", "-C", str(directory), "describe", "--always", "--dirty", "--exclude=*")


def make_columns(build_root):
    """Builds everything and returns columns of speed and memory tables."""
    options = ["-DCUW4_BUILD_TESTS=OFF", "-DCUW4_BUILD_BENCHMARKS=ON"]
    build(ROOT, build_root / "cuw4", *options, "-DCUW4_ENABLE_CHECKS=OFF")
    build(ROOT, build_root / "cuw4-checks", *options, "-DCUW4_ENABLE_CHECKS=ON")
    version = describe_source(ROOT)
    release = build_root / "cuw4/cuw4/libcuw4.so"
    cuw4 = Column("cuw4", "cuw4", release, version=version)
    checks = Column("cuw4+checks", "cuw4", build_root / "cuw4-checks/cuw4/libcuw4.so", version=version)
    categories = Column("cuw4+cat", "cuw4-categories", release, version=version)

    extra = []
    for title, path in ARGS.extra:
        if path.suffix == ".conf":
            extra.append(Column(title, "cuw4", release, {"CUW4_CONFIG": str(path)}, f"{version} with {path}"))
        else:
            extra.append(Column(title, "cuw4", path, version=str(path)))

    others, others_checks = [], []
    if ARGS.cuw3:
        options = ["-DCUW3_BUILD_TESTS=OFF", "-DCUW3_BUILD_BENCHMARKS=OFF"]
        build(ARGS.cuw3, build_root / "cuw3", *options, "-DCUW3_DISABLE_GENERAL_CHECKS=ON")
        build(ARGS.cuw3, build_root / "cuw3-checks", *options, "-DCUW3_DISABLE_GENERAL_CHECKS=OFF")
        version = describe_source(ARGS.cuw3)
        others.append(Column("cuw3", "cuw3", build_root / "cuw3/cuw3/libcuw3.so", version=version))
        others_checks.append(Column("cuw3+checks", "cuw3", build_root / "cuw3-checks/cuw3/libcuw3.so", version=version))

    system = [Column("glibc", "glibc")]
    for name, path in ("tcmalloc", ARGS.tcmalloc), ("tbbmalloc", ARGS.tbbmalloc):
        system.append(Column(name, name, path, version=os.path.basename(os.path.realpath(path))))

    def chosen(columns):
        return [column for column in columns if re.search(ARGS.allocators, column.title)]

    return (chosen([cuw4, categories, *extra, checks, *others, *others_checks, *system]),
            chosen([cuw4, categories, *extra, *others, *system]))


def show_progress(text):
    if sys.stderr.isatty():
        print(f"\r\033[K{text}", end="", file=sys.stderr, flush=True)


def sacrifice():
    """If the system runs out of memory, the benchmark is killed and not something else."""
    Path("/proc/self/oom_score_adj").write_text("1000")


def run_once(program, column, arguments, cell):
    """Nothing is inherited from the environment: variables like LD_PRELOAD or GLIBC_TUNABLES would change the result."""
    command = [str(program), column.adapter, str(column.library), *map(str, arguments)]
    try:
        process = subprocess.run(command, env=column.environment, capture_output=True, text=True, timeout=ARGS.timeout,
                                 preexec_fn=sacrifice)
    except subprocess.TimeoutExpired:
        cell.failures.append(f"no result in {ARGS.timeout} s")
        return
    if process.returncode < 0:
        reason = (process.stderr.strip().splitlines() or ["no message"])[-1]
        if -process.returncode == signal.SIGKILL:
            reason = "the system could have run out of memory, see the kernel log"
        cell.failures.append(f"killed by {signal.Signals(-process.returncode).name}: {reason}")
        return
    try:
        result = json.loads(process.stdout)
    except json.JSONDecodeError:
        result = {"failed": f"exit code {process.returncode}, unexpected output: {process.stdout[:200]!r}"}
    if "failed" in result:
        cell.failures.append(result["failed"])
        return
    column.version = column.version or result["version"]
    cell.results.append(result)


def columns_of(scenario, columns):
    """Without known lifetimes cuw4+cat does the same as cuw4, it is not measured."""
    return [column for column in columns if scenario["lifetimes"] or column.adapter != "cuw4-categories"]


def run_all(program, rows, repeat, kind, raw):
    """`rows` maps a name of a row to its columns and arguments of the program. Returns cells by the name of the row and the title of the
    column."""
    cells = {(row, column.title): Cell() for row, (columns, _) in rows.items() for column in columns}
    order = random.Random(1)
    for i in range(repeat):
        for number, (row, (columns, arguments)) in enumerate(rows.items()):
            show_progress(f"{kind}: repetition {i + 1} of {repeat}, row {number + 1} of {len(rows)}")
            for column in order.sample(columns, len(columns)):
                run_once(program, column, arguments, cells[row, column.title])
    show_progress("")
    for (row, title), cell in cells.items():
        raw.append({"kind": kind, "row": row, "column": title, "results": cell.results, "failures": cell.failures})
    return cells


def format_number(value):
    return f"{value:.0f}" if value >= 100 else f"{value:.1f}"


def format_values(values):
    median, low, high = statistics.median(values), min(values), max(values)
    text = format_number(median)
    if max(median - low, high - median) > 0.02 * median:
        text += f" ({format_number(low)}-{format_number(high)})"
    return text


def format_speed(cell):
    if not cell:
        return "-"
    return format_values([r["ns"] for r in cell.results]) if cell.results else "failed"


def print_table(header, lines):
    print("| " + " | ".join(header) + " |")
    print("| :--- |" + " ---: |" * (len(header) - 1))
    for line in lines:
        print("| " + " | ".join(line) + " |")
    print()


def print_failures(cells):
    for (row, title), cell in cells:
        for failure in sorted(set(cell.failures)):
            total = len(cell.failures) + len(cell.results)
            print(f"- {title}, {row}: {cell.failures.count(failure)} of {total} runs have failed: {failure}")
    if any(cell.failures for _, cell in cells):
        print()


def print_scenarios(scenarios):
    for scenario in scenarios:
        print(f"- `{scenario['name']}`: {scenario['description']}")
    print()


def list_scenarios(program):
    return [s for s in json.loads(output(str(program), "list")) if re.search(ARGS.filter, s["name"])]


def run_speed(program, columns, raw):
    scenarios = list_scenarios(program)
    tables = {1: [s for s in scenarios if s["min_threads"] == 1]}
    tables.update({threads: [s for s in scenarios if s["threaded"]] for threads in ARGS.threads})
    cpus = ",".join(map(str, physical_cores_first()))
    rows = {(s["name"], threads): (columns_of(s, columns), (s["name"], threads, ARGS.duration, cpus))
            for threads, table in tables.items() for s in table}
    cells = run_all(program, rows, ARGS.speed_repeat, "speed", raw)

    print("## Speed\n")
    print("Nanoseconds that a thread spends to allocate one object, write to it and free it, less is better. If the number does not grow "
          "with the number of threads, the allocator scales perfectly. Writes: every cacheline in `tiny-*`, `small-*`, "
          "`moderate-*` and `thread-churn`, every page (4 KiB) in others if not said otherwise. "
          f"{ARGS.speed_repeat} runs of {ARGS.duration} ms after a warm-up, threads are pinned to cpus.\n")
    print_scenarios(scenarios)
    for threads, table in tables.items():
        if not table:
            continue
        print(f"### {threads} thread{'s' if threads > 1 else ''}\n")
        lines = []
        for scenario in table:
            row = [cells.get(((scenario["name"], threads), column.title)) for column in columns]
            lines.append([scenario["name"], *map(format_speed, row)])
        print_table(["ns", *(column.title for column in columns)], lines)
        print_failures([((name, title), cell) for ((name, count), title), cell in cells.items() if count == threads])


def run_memory(program, columns, raw):
    scenarios = list_scenarios(program)
    rows = {s["name"]: (columns_of(s, columns), (s["name"], ARGS.live)) for s in scenarios}
    cells = run_all(program, rows, ARGS.memory_repeat, "memory", raw)

    print("## Memory\n")
    print("MiB, less is better. Resident memory is `Rss` of `/proc/self/smaps_rollup` minus its value before the first allocation. "
          "The peak is the greatest of about 100 samples. Live is the sum of requested sizes. Trim: `cuw4_reclaim` in every thread + "
          "`cuw4_cleanup` in a loop, the same for cuw3, `malloc_trim`, `MallocExtension_MarkThreadIdle` in every thread + "
          f"`MallocExtension_ReleaseFreeMemory`, `scalable_allocation_command`. Runs: {ARGS.memory_repeat}, target of live memory: "
          f"{ARGS.live} MiB.\n")
    for scenario in scenarios:
        print(f"### {scenario['name']}\n\n{scenario['description']}\n")
        lines = []
        for column in columns_of(scenario, columns):
            results = cells[scenario["name"], column.title].results
            values = ["failed"] * len(MEMORY_COLUMNS)
            if results:
                table = {key: [r[key] / MIB for r in results] for key in MEMORY_COLUMNS if key != "ratio"}
                table["ratio"] = [rss / live for rss, live in zip(table["peak_rss"], table["peak_live"])]
                values = [format_values(table[key]) for key in MEMORY_COLUMNS]
            lines.append([column.title, *values])
        print_table(["MiB", *MEMORY_COLUMNS.values()], lines)
        print_failures([(key, cell) for key, cell in cells.items() if key[0] == scenario["name"]])


def print_environment(build_root, columns, load, seconds):
    cpu = re.search(r"^model name\s*: (.*)$", read("/proc/cpuinfo"), re.M)
    cpufreq = "/sys/devices/system/cpu/cpu0/cpufreq"
    preference = read(f"{cpufreq}/energy_performance_preference")
    memory = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / (1 << 30)
    print("## Environment\n")
    print(f"- date: {datetime.date.today()}, {ARGS.mode} mode, {seconds / 60:.0f} min")
    print(f"- cpu: {cpu[1] if cpu else platform.machine()}, {os.cpu_count()} logical cpus, {memory:.0f} GiB of memory")
    print(f"- governor: {read(cpufreq + '/scaling_governor')} ({read(cpufreq + '/scaling_driver')}, {preference})")
    print(f"- kernel: {platform.release()}, transparent huge pages: {read('/sys/kernel/mm/transparent_hugepage/enabled')}")
    print(f"- load average before the start: {load:.2f}" + (", THE MACHINE WAS NOT IDLE" if load > 1 else ""))
    print(f"- cuw4 and benchmarks: {describe_build(build_root / 'cuw4')}")
    if ARGS.cuw3:
        print(f"- cuw3: {describe_build(build_root / 'cuw3')}")
    else:
        print("- cuw3 was not measured: no path to its sources")
    for column in columns:
        print(f"- {column.title}: {column.version or 'not available'}")
    print()


def parse_arguments():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mode", choices=MODES, help="quick: about 2 minutes, only to see that everything works; full: about 45 minutes")
    parser.add_argument("--cuw3", type=Path, default=os.environ.get("CUW3_SOURCE"), metavar="DIR",
                        help="sources of cuw3, they are not modified (default: environment variable CUW3_SOURCE)")
    parser.add_argument("--only", choices=["speed", "memory"], help="run only one of the programs")
    parser.add_argument("--filter", default="", metavar="REGEX", help="scenarios to run")
    parser.add_argument("--allocators", default="", metavar="REGEX", help="columns to measure, e.g. '^cuw4$|glibc'")
    parser.add_argument("--extra", action="append", default=[], metavar="NAME=PATH",
                        help="additional column for cuw4: a config (*.conf) or another build of the library")
    parser.add_argument("--threads", metavar="N,...",
                        help="even numbers of threads (default: 4, in full mode also the number of physical cores)")
    parser.add_argument("--duration", type=int, metavar="MS", help="time of one measurement of speed")
    parser.add_argument("--speed-repeat", type=int, metavar="N")
    parser.add_argument("--memory-repeat", type=int, metavar="N")
    parser.add_argument("--live", type=int, metavar="MIB", help="live memory of memory scenarios")
    parser.add_argument("--timeout", type=int, default=300, metavar="S", help="limit for one process (default: 300)")
    parser.add_argument("--tcmalloc", default="/usr/lib/libtcmalloc_minimal.so.4", metavar="PATH")
    parser.add_argument("--tbbmalloc", default="/usr/lib/libtbbmalloc.so.2", metavar="PATH")
    parser.add_argument("--build-root", type=Path, default=ROOT / "build-benchmarks", metavar="DIR")
    parser.add_argument("--jobs", type=int, default=os.cpu_count(), metavar="N", help="parallel build jobs")
    parser.add_argument("--raw", type=Path, metavar="FILE", help="write all results as json")
    args = parser.parse_args()

    for name, value in MODES[args.mode].items():
        if getattr(args, name) is None:
            setattr(args, name, value)
    if args.threads:
        args.threads = sorted({int(n) for n in args.threads.split(",")})
    else:
        cores = {read(path) for path in Path("/sys/devices/system/cpu").glob("cpu*/topology/thread_siblings_list")}
        args.threads = sorted({4, max(len(cores) & ~1, 2)} if args.mode == "full" else {4})
    if any(n < 2 or n % 2 for n in args.threads):
        parser.error("--threads: numbers must be even and positive")
    if any("=" not in extra for extra in args.extra):
        parser.error("--extra: NAME=PATH is expected")
    args.extra = [(name, Path(path).resolve()) for name, path in (extra.split("=", 1) for extra in args.extra)]
    for _, path in args.extra:
        if not path.is_file():
            parser.error(f"--extra: no file {path}")
    args.build_root = args.build_root.resolve()
    return args


def main():
    load = os.getloadavg()[0]
    speed_columns, memory_columns = make_columns(ARGS.build_root)
    programs = ARGS.build_root / "cuw4/benchmarks"
    start = time.monotonic()
    raw = []
    print("# Benchmarks\n")
    if ARGS.only != "memory":
        run_speed(programs / "bench_speed", speed_columns, raw)
    if ARGS.only != "speed":
        run_memory(programs / "bench_memory", memory_columns, raw)
    columns = {column.title: column for column in [*memory_columns, *speed_columns] if column.version}
    print_environment(ARGS.build_root, columns.values(), load, time.monotonic() - start)
    if ARGS.raw:
        ARGS.raw.write_text(json.dumps(raw, indent=1))


if __name__ == "__main__":
    ARGS = parse_arguments()
    main()
