"""Build the experimental Sable app with a C SIMD parser DLL."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys


SOURCES = Path(__file__).resolve().parent / "sources"


def simd_source(source):
    edits = (
        ("fn row_boundary(", """using SimdParser = fn(ptr, int, int, ptr, FindByte, ptr) -> int
using SimdSupported = fn() -> int

fn row_boundary("""),
        ("    result: ptr @ 48", "    result: ptr @ 48\n    decode: ptr @ 56"),
        ("        errors = errors + aggregate_words(data, lo, hi, table, find)", """        let decode = work.decode as SimdParser
        errors = errors + decode(data, lo, hi, table, find, (&aggregate_words) as ptr)"""),
        ("fn aggregate_all(data: ptr, size: int, groups: ptr, find: FindByte)",
         "fn aggregate_all(data: ptr, size: int, groups: ptr, find: FindByte, decode: SimdParser)"),
        ("malloc(56) as AggregateWork", "malloc(64) as AggregateWork"),
        ("    work.result = groups", "    work.result = groups\n    work.decode = decode as ptr"),
        ("    let start_ticks = app_ticks(clock)", """    let start_ticks = app_ticks(clock)
    if simd_has_avx2() == 0 { return 5 }
    let simd = load_library("general_simd.dll")
    if simd == 0 { return 6 }
    let supported = get_proc(simd, "general_simd_supported") as SimdSupported
    if supported == 0 || supported() == 0 { return 5 }
    let decode = get_proc(simd, "aggregate_simd") as SimdParser
    if decode == 0 { return 7 }"""),
        ("aggregate_all(mapping.data, mapping.len, groups as ptr, find)",
         "aggregate_all(mapping.data, mapping.len, groups as ptr, find, decode)"),
    )
    for old, new in edits:
        if source.count(old) != 1:
            raise RuntimeError(f"general.sb changed; update the SIMD adapter: {old}")
        source = source.replace(old, new)
    return source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--compiler", type=Path, default=Path("bin/Release/sable.exe"))
    parser.add_argument("--cc", default="x86_64-w64-mingw32-gcc")
    parser.add_argument("--isa", choices=("avx2", "vbmi"), default="avx2")
    parser.add_argument("--inline-reject", action="store_true")
    parser.add_argument("--batch-rows", choices=(1, 2), type=int, default=1)
    args = parser.parse_args()
    if args.batch_rows == 2 and args.isa != "vbmi":
        parser.error("--batch-rows 2 requires --isa vbmi")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    for name in ("app_clock.sb", "app_mapped.sb"):
        shutil.copyfile(SOURCES / name, out / name)
    (out / "general_avx2.sb").write_text(simd_source((SOURCES / "general.sb").read_text()))
    flags = []
    if args.isa == "vbmi":
        flags.append("-DGENERAL_SIMD_VBMI")
    if args.inline_reject:
        flags.append("-DGENERAL_SIMD_REJECT_INLINE")
    if args.batch_rows == 2:
        flags.append("-DGENERAL_SIMD_BATCH2")
    subprocess.run([
        args.cc, "-std=c11", "-O3", "-march=x86-64", "-fwrapv", "-Wall", "-Wextra", "-Werror",
        *flags, "-shared", str(SOURCES / "general_simd.c"), "-o", "general_simd.dll",
    ], cwd=out, check=True)
    launch = [] if sys.platform == "win32" else ["wine"]
    subprocess.run(
        [*launch, str(args.compiler.resolve()), "--fast", "general_avx2.sb"],
        cwd=out, env={**os.environ, "WINEDEBUG": "-all"}, check=True,
    )


if __name__ == "__main__":
    main()
