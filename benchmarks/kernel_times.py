"""Serial Sable/GCC kernel timings. Run alongside run.py, not in place of it."""
import argparse
import os
import re
import shutil
import statistics
import tempfile
from pathlib import Path

from run import BENCHMARKS, BENCH_C, OUT_DIR, find_sable_bin, run_proc
from app_times import APP_IDS, measure_apps

SABLE_CLOCK = '''
using BenchClock = fn(ptr) -> int
fn bench_ticks(clock: BenchClock) -> int {
    var stamp = 0
    if clock((&stamp) as ptr) == 0 { return 0 }
    return stamp
}
fn main() -> int {
    let kernel = load_library("kernel32.dll")
    let clock = get_proc(kernel, "QueryPerformanceCounter") as BenchClock
    let freq = get_proc(kernel, "QueryPerformanceFrequency") as BenchClock
    if clock == 0 || freq == 0 { return 1 }
    let hz = bench_ticks(freq)
    let a = bench_ticks(clock)
    let result = bench_kernel()
    let b = bench_ticks(clock)
    print_int(result & 4294967295)
    print_int(b - a)
    print_int(hz)
    return 0
}
'''
C_CLOCK = '''
#undef main
#include <windows.h>
#include <stdio.h>
int main(void) {
    LARGE_INTEGER a, b, hz;
    if (!QueryPerformanceFrequency(&hz) || !QueryPerformanceCounter(&a)) return 1;
    volatile unsigned result = (unsigned)bench_kernel();
    if (!QueryPerformanceCounter(&b)) return 1;
    printf("%u\\n%lld\\n%lld\\n", result, b.QuadPart-a.QuadPart, hz.QuadPart);
    return 0;
}
'''


def checked(cmd, cwd):
    p = run_proc(cmd, cwd=cwd)
    if p.returncode:
        raise RuntimeError(f'{cmd}: {p.stdout}{p.stderr}')
    return p.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-n', type=int, default=5)
    parser.add_argument('--only', nargs='+', choices=[*APP_IDS, *(b['id'] for b in BENCHMARKS)])
    parser.add_argument('--baseline-sable', type=Path, help='also time a saved Sable compiler')
    parser.add_argument('--app-rows', type=int, default=2_000_000)
    parser.add_argument('--dense-items', type=int, default=4_194_307)
    parser.add_argument('--app-work-dir', type=Path, default=OUT_DIR,
                        help='filesystem location for app executables, inputs and reports')
    parser.add_argument('--general-peer', action='append', default=[], metavar='NAME=EXE',
                        help='time a prebuilt Windows general executable using the same fixtures')
    args = parser.parse_args()
    if args.n < 1 or args.app_rows < 1 or not 1 <= args.dense_items <= 16_777_216:
        parser.error('need positive runs/rows and dense-item count in 1..16777216')
    launch = [] if os.name == 'nt' else ['wine']
    gcc = shutil.which('x86_64-w64-mingw32-gcc' if launch else 'gcc')
    sable = find_sable_bin()
    micro = [b for b in BENCHMARKS if not args.only or b['id'] in args.only]
    apps = [name for name in APP_IDS if not args.only or name in args.only]
    general_peers = {}
    for peer in args.general_peer:
        name, sep, path = peer.partition('=')
        if (not name or not sep or not path or name in {'sable', 'baseline'} or
                name in general_peers or not Path(path).is_file() or 'general' not in apps):
            parser.error(f'invalid general peer: {peer}')
        general_peers[name] = Path(path).resolve()
    if not sable or (micro and not gcc):
        parser.error('need Sable and, for the microbenchmarks, a Windows-targeting GCC')
    baseline = args.baseline_sable
    if baseline:
        baseline = baseline.resolve()
        if not baseline.is_file():
            parser.error(f'baseline compiler does not exist: {baseline}')
    OUT_DIR.mkdir(exist_ok=True)
    if apps:
        measure_apps(apps, sable, baseline, args.n, launch, args.app_rows, args.dense_items,
                     general_peers, args.app_work_dir.resolve())
    for bench in micro:
        with tempfile.TemporaryDirectory(dir=OUT_DIR, ignore_cleanup_errors=True) as tmp:
            d = Path(tmp)
            source, count = re.subn(r'(?m)^((?:fn|function int) )main\(', r'\1bench_kernel(', bench['sable_file'].read_text())
            if count != 1:
                raise ValueError(f"missing entry in {bench['id']}")
            (d/'s.sb').write_text(source + SABLE_CLOCK)
            (d/'g.c').write_text('#define main bench_kernel\n' + BENCH_C.read_text() + C_CLOCK)
            checked([*launch, str(sable), '--fast', 's.sb'], d)
            checked([gcc, '-O3', '-march=native', '-fwrapv', f"-DBENCH={bench['c_macro']}", 'g.c', '-o', 'g.exe'], d)
            timings = {'s': [], 'g': []}
            if baseline:
                shutil.copyfile(d/'s.sb', d/'b.sb')
                checked([*launch, str(baseline), '--fast', 'b.sb'], d)
                timings['b'] = []
            results = set()
            order = list(timings)
            for i in range(args.n + 1):
                start = i % len(order)
                for name in order[start:] + order[:start]:
                    result, ticks, hz = map(int, checked([*launch, str(d/(name+'.exe'))], d).split())
                    if ticks < 0 or hz <= 0:
                        raise RuntimeError('invalid clock sample')
                    results.add(result)
                    if i:
                        timings[name].append(ticks * 1000 / hz)
            if len(results) != 1:
                raise RuntimeError(f"{bench['id']} result mismatch: {results}")
            med = {key: statistics.median(values) for key, values in timings.items()}
            comparison = f"  baseline {med['b']:.4f} ms" if baseline else ''
            if baseline and min(med['s'], med['b']) > 0.001:
                comparison += f" ({med['b'] / med['s']:.2f}x)"
            print(f"{bench['id']:12} sable {med['s']:10.4f} ms  gcc {med['g']:10.4f} ms{comparison}  result {results.pop()}", flush=True)


if __name__ == '__main__':
    main()
