"""Compare exact bit-packed and word-wide storage using the same Sable SIMD backend."""
import argparse
import math
import os
import statistics
import tempfile
from pathlib import Path

from kernel_times import SABLE_CLOCK, checked, find_sable_bin


MODES = {
    # width: (input maximum, addition, xor)
    8: (127, 17, 85),
    6: (31, 5, 21),
    4: (7, 3, 5),
    3: (3, 1, 5),
    2: (1, 1, 1),
    1: (1, 0, 1),
}


def source(count, packed, bits=8, library=False):
    stride = 64 // bits if packed else 1
    words = count // stride
    maximum, add, xor = MODES[bits]
    assert maximum + add < 1 << bits
    expected_input = "((i ^ (i >> 6)) & 1)" if bits == 1 else f"(i & {maximum})"
    init = f"src[i] = {expected_input}"
    verify = "let actual = dst[i]"
    bias, mask = str(add), str(xor)
    if packed:
        def broadcast(value):
            return sum(value << (j * bits) for j in range(stride))

        bias, mask = str(broadcast(add)), str(broadcast(xor))
        if bits == 1:
            mask = "(0 - 1)"
            init = "src[i] = (0 - (i & 1)) ^ (0 - 6148914691236517206)"
        else:
            terms = " | ".join(f"(((i * {stride} + {j}) & {maximum}) << {j * bits})" for j in range(stride))
            init = f"src[i] = {terms}"
        verify = f"let actual = (dst[i / {stride}] >> ((i % {stride}) * {bits})) & {(1 << bits) - 1}"
    transform = f"src[i] ^ {mask}" if add == 0 else f"(src[i] + {bias}) ^ {mask}"
    imports = ""
    setup = f'''
    let src = malloc({words} * 8) as *int
    let dst = malloc({words} * 8) as *int
    if src == 0 || dst == 0 {{ return 1 }}
    defer free(src)
    defer free(dst)
'''
    operation = f"parallel for i in range(0, {words}) {{ dst[i] = {transform} }}"
    if packed and library:
        imports = "import packed\n"
        setup = f'''
    let input = packed_new({count}, {bits})
    let output = packed_new({count}, {bits})
    if input == 0 || output == 0 {{ return 1 }}
    defer packed_free(input)
    defer packed_free(output)
    let src = input.data as *int
    let dst = output.data as *int
'''
        operation = f"if !packed_add_xor(output, input, {add}, {xor}) {{ return 4 }}"
    clock = SABLE_CLOCK.split("fn main()", 1)[0]
    return imports + clock + f'''
fn main() -> int {{
    {setup}
    parallel for i in range(0, {words}) {{ {init} }}
    parallel for i in range(0, {words}) {{ dst[i] = 0 }}

    let kernel = load_library("kernel32.dll")
    let clock = get_proc(kernel, "QueryPerformanceCounter") as BenchClock
    let freq = get_proc(kernel, "QueryPerformanceFrequency") as BenchClock
    if clock == 0 || freq == 0 {{ return 2 }}
    let hz = bench_ticks(freq)
    let a = bench_ticks(clock)
    {operation}
    let b = bench_ticks(clock)

    var sum = 0
    var i = 0
    while i < {count} {{
        {verify}
        if actual != (({expected_input} + {add}) ^ {xor}) {{ return 3 }}
        sum = sum + actual
        i = i + 1
    }}
    print_int(sum)
    print_int(b - a)
    print_int(hz)
    return 0
}}
'''


def measure(count, runs, exe, bits, library):
    launch = [] if os.name == "nt" else ["wine"]
    maximum, add, xor = MODES[bits]
    expected = count // (maximum + 1) * sum((x + add) ^ xor for x in range(maximum + 1))
    print(f"{bits} bits; {64 // bits} values per word", flush=True)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        cwd = Path(tmp)
        measurements = {"wide": [], "packed": []}
        for name in measurements:
            (cwd / f"probe_{name}.sb").write_text(source(count, name == "packed", bits, library))
            checked([*launch, str(exe), "--fast", f"probe_{name}.sb"], cwd)
        paired = []
        for i in range(runs + 1):
            names = list(measurements)
            sample = {}
            for name in names if i % 2 else names[::-1]:
                values = checked([*launch, str(cwd / f"probe_{name}.exe")], cwd)
                checksum, ticks, hz = map(int, values.split())
                if checksum != expected or ticks <= 0 or hz <= 0:
                    raise RuntimeError(f"{name}: invalid measurement: {values}")
                sample[name] = ticks * 1000 / hz
            if i:
                paired.append(sample["wide"] / sample["packed"])
                for name, ms in sample.items():
                    measurements[name].append(ms)
        for name, times in measurements.items():
            print(f"{name:6} {statistics.median(times):8.3f} ms  ({min(times):.3f}–{max(times):.3f})")
        print(f"{statistics.median(paired):.2f}x median paired speedup; {count:,} values checked per run; checksum {expected}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--count", type=int)
    parser.add_argument("--bits", type=int, nargs="+", choices=MODES, default=[8])
    parser.add_argument("--library", action="store_true", help="time stdlib packed_add_xor instead of an inline packed loop")
    parser.add_argument("-n", type=int, default=9)
    parser.add_argument("--compiler", type=Path, default=find_sable_bin())
    args = parser.parse_args()
    multiple = math.lcm(128, *(64 // bits for bits in args.bits))
    count = (16_777_216 // multiple) * multiple if args.count is None else args.count
    if count <= 0 or count % multiple or args.n <= 0 or not args.compiler:
        parser.error(f"need a compiler, positive -n, and a positive --count divisible by {multiple}")
    for bits in args.bits:
        measure(count, args.n, args.compiler.resolve(), bits, args.library)


if __name__ == "__main__":
    main()
