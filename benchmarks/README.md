# Benchmarking generated code

`python3 benchmarks/run.py` reports end-to-end execution, including process
startup and Wine on Linux.

For elapsed time inside the executable, use:

```sh
python3 benchmarks/kernel_times.py --only general general_dense -n 7
python3 benchmarks/kernel_times.py -n 7 \
    --baseline-sable /path/to/saved/sable.exe \
    --only general general_closed_loop hft math_vec branch_vec memory
```

`general` is the runtime-input analytics app. It reads `input.csv` (headerless
`account,quantity,price_cents` rows), validates records, aggregates by account,
and writes sorted `report.csv` with counts, quantities, revenue, and a rejected
row count. It runs on small, mixed LF/CRLF and malformed, and large inputs.
The Sable implementation maps input and processes large files in parallel;
the read stage measures mapping, while page faults and actual input scans are
included in aggregation. Parse workers claim newline-aligned chunks from
a shared cursor and accumulate into private tables. The C port has a
buffered serial build and a mapped parallel build (`-DGENERAL_PARALLEL`).
Add `-DGENERAL_DYNAMIC_CHUNKS` to match Sable's dynamic scheduling; without
it, each parse shard has a fixed input range. Both use the same decimal
decoder, merge layout, and report partitioning, but separate worker runtimes.
Use `--app-work-dir` to choose the fixture filesystem.
`general_dense` transforms full-width runtime words and writes every result to
`report.bin` through a file API. Inputs are generated after compilation, and an
independent Python oracle verifies every output byte on every run. App timings
report read, compute, and report/write stages. Optional comparisons are against
a saved Sable compiler, not against the Python oracle. `--app-rows` and
`--dense-items` control the largest inputs.

To compare `general` with other compilers, build the shared C port as a
Windows executable and pass it as a peer. The runner rotates all executables
through the same inputs and checks every report against the Python oracle.

```sh
x86_64-w64-mingw32-gcc -O3 -march=native -fwrapv -DGENERAL_PARALLEL \
    -DGENERAL_DYNAMIC_CHUNKS benchmarks/sources/general.c -o /tmp/general-gcc.exe
python3 benchmarks/kernel_times.py --only general -n 7 \
    --general-peer gcc-mapped=/tmp/general-gcc.exe
```

Omit both defines for the older serial architecture, including MSVC and
TCC builds. The mapped build currently uses GCC's `__builtin_ctzll`.
Add `-DGENERAL_DEFERRED_DECIMAL` to use the boundary-first scalar decoder.

The optional AVX2 prototype uses a C DLL for separator scanning and decimal
conversion inside the Sable worker pipeline. Unsupported rows and the short
tail go through the existing Sable parser. The build requires AVX2 at runtime
and keeps its DLL beside the generated executable. It is not a Sable codegen
result and is not the default parser.
`--isa vbmi` additionally requires AVX-512 VBMI, BW and VL and gathers the field
bytes from the already-loaded vector. `--inline-reject` skips the scalar
callback when the vector scan has proved the row invalid and also found its
newline. Long rejects and the tail still use the existing fallback.
With `--isa vbmi --batch-rows 2`, a 64-byte scan can decode two rows in one
batch. If either row fails the batch checks, the parser retries at the
original cursor using the one-row path.

```sh
python3 benchmarks/build_general_simd.py /tmp/general-avx2
python3 benchmarks/kernel_times.py --only general -n 7 \
    --general-peer avx2=/tmp/general-avx2/general_avx2.exe \
    --general-peer gcc-mapped=/tmp/general-gcc.exe
```

The old scalar `general` is now `general_closed_loop`: a work-elimination test,
not a measure of runtime-input throughput. The original `_vec` cases can
demonstrate sparse-output elimination; `general_dense` measures a transform
that has to write all its results.

Save a copy of the compiler executable before changing the backend. The runner
builds the same workload with each compiler, rotates which binary runs first,
and prints medians. The microbenchmarks compare 32-bit results against
Windows-targeting GCC; the app benchmarks do not require GCC. Linux
additionally needs Wine.

For microbenchmarks, the timer starts just before the workload function and stops just after it.
Allocations, frees, and worker setup **inside** that function still count.
Process startup and printing the result do not. `math`, `state`, and `branch`
may be optimized down to timer resolution; those samples do not establish a
meaningful speedup ratio.

## Exact bit-packing experiment

```sh
python3 benchmarks/profile_packed_bytes.py --bits 8 6 4 3 2 1 --count 33546240 -n 9
python3 benchmarks/profile_packed_bytes.py --library --bits 8 4 1 --count 33554432 -n 9
```

Each width compares the same values and transform in a wide buffer and a
packed buffer. Packed fields never cross word boundaries, so 6 bits fit
ten fields per word and 3 bits fit twenty-one. The input range and addend
keep addition from carrying across fields; XOR is lane-independent.
The 1-bit variant flips booleans. Every decoded output is checked against the
scalar result. Timing covers the transform, including parallel dispatch,
but excludes Wine startup, allocation, first touch, and verification.

This tests an explicit representation change, not automatic narrowing of
`*int` buffers. It does not measure packing and unpacking overhead for data
that must remain externally visible as 64-bit words.

`--library` measures the public `packed` module, including mask construction.
`packed_new` creates a zeroed buffer with a caller-selected width (1–63 bits),
`packed_set` rejects values that do not fit, and `packed_add_xor` applies exact
per-field wrapping arithmetic. Large maps use the auto-vectorized parallel
backend; small maps run serially.
