"""Runtime-input fixtures with independently checked full outputs."""
import random
import re
import shutil
import statistics
import struct
import tempfile
from pathlib import Path

from run import OUT_DIR, SOURCES_DIR, run_proc

APP_IDS = ("general", "general_dense")
CSV_ROW = re.compile(rb"([0-9]{1,7}),(-?[0-9]{1,7}),([0-9]{1,7})")
DENSE_MASK = 0x1E3779B97F4A7C15
U64 = (1 << 64) - 1


def csv_fixture(directory, count, messy, seed):
    rng = random.Random(seed)
    path = directory / "input.csv"
    bad = ("999999,2,7", "12,,45", "8,-99999,2", "7,3,2000000", "1,2,3,4", "", "7, 9,4")
    with path.open("wb") as file:
        for i in range(count):
            account = rng.randrange(65536) if i % 5 == 0 else rng.randrange(1024)
            row = f"{account},{rng.randrange(-7000, 10001)},{rng.randrange(1000001)}"
            if messy and i % 29 == 0:
                row = rng.choice(bad)
            line_end = b"\r\n" if messy and i % 3 == 0 else b"\n"
            if not (messy and i == count - 1 and row):
                file.write(row.encode("ascii") + line_end)
            else:
                file.write(row.encode("ascii"))

    rejected = 0
    totals = {}
    with path.open("rb") as file:
        for raw in file:
            row = raw.removesuffix(b"\n")
            if raw.endswith(b"\r\n"):
                row = row.removesuffix(b"\r")
            match = CSV_ROW.fullmatch(row)
            if match:
                account, quantity, price = map(int, match.groups())
                if account < 65536 and abs(quantity) <= 10000 and price <= 1000000:
                    bucket = totals.setdefault(account, [0, 0, 0])
                    bucket[0] += 1
                    bucket[1] += quantity
                    bucket[2] += quantity * price
                    continue
            rejected += 1
    report = [f"rejected,{rejected}\naccount,records,quantity,revenue_cents\n"]
    report.extend(f"{account},{n},{q},{r}\n" for account, (n, q, r) in sorted(totals.items()))
    (directory / "expected.csv").write_bytes("".join(report).encode("ascii"))


def dense_fixture(directory, count):
    rng = random.Random(127)
    with (directory / "input.bin").open("wb") as input_file, (directory / "expected.bin").open("wb") as expected:
        for start in range(0, count, 32768):
            size = min(count - start, 32768)
            data = rng.randbytes(size * 8)
            input_file.write(data)
            output = bytearray(len(data))
            for i, (x,) in enumerate(struct.iter_unpack("<Q", data)):
                struct.pack_into("<Q", output, i * 8, ((x + (start + i) * 17) & U64) ^ DENSE_MASK)
            expected.write(output)


def verify_report(expected, observed):
    with expected.open("rb") as left, observed.open("rb") as right:
        offset = 0
        while True:
            a, b = left.read(1 << 20), right.read(1 << 20)
            if a != b:
                diff = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
                raise RuntimeError(f"{observed}: output first differs at byte {offset + diff}")
            if not a:
                return offset
            offset += len(a)


def checked(cmd, cwd):
    proc = run_proc(cmd, cwd)
    if proc.returncode:
        raise RuntimeError(f"{cmd}: exit {proc.returncode}\n{proc.stdout}{proc.stderr}")
    return proc.stdout


def measure_apps(selected, compiler, baseline, runs, launch, rows, dense_items, general_peers, work_dir=OUT_DIR):
    work_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=work_dir, ignore_cleanup_errors=True) as temp:
        root = Path(temp)
        builds = {"sable": compiler}
        if baseline:
            builds["baseline"] = baseline
        for app in selected:
            exes = {}
            for tag, cc in builds.items():
                compile_dir = root / app / tag
                compile_dir.mkdir(parents=True)
                extras = ("app_mapped.sb",) if app == "general" else ()
                for source in (f"{app}.sb", "app_clock.sb", *extras):
                    shutil.copyfile(SOURCES_DIR / source, compile_dir / source)
                checked([*launch, str(cc), "--fast", f"{app}.sb"], compile_dir)
                exes[tag] = compile_dir / f"{app}.exe"
            if app == "general":
                exes.update(general_peers)

            fixtures = ("small", "messy", "large") if app == "general" else ("full",)
            for fixture in fixtures:
                directory = root / app / fixture
                directory.mkdir()
                if app == "general":
                    count, messy, seed = {
                        "small": (min(rows, 2048), False, 91),
                        "messy": (min(rows, 65537), True, 92),
                        "large": (rows, True, 93),
                    }[fixture]
                    csv_fixture(directory, count, messy, seed)
                    suffix = "csv"
                else:
                    count = dense_items
                    dense_fixture(directory, count)
                    suffix = "bin"
                result, expected = (directory / f"{stem}.{suffix}" for stem in ("report", "expected"))
                metrics = {name: [] for name in exes}
                verified = 0
                for i in range(runs + 1):
                    order = list(exes)
                    offset = i % len(order)
                    for name in order[offset:] + order[:offset]:
                        result.unlink(missing_ok=True)
                        hz, *ticks = map(int, checked([*launch, str(exes[name])], directory).split())
                        if len(ticks) != 3 or hz <= 0 or min(ticks) < 0:
                            raise RuntimeError(f"{app}: bad timing sample: {hz}, {ticks}")
                        verified = verify_report(expected, result)
                        if i:
                            metrics[name].append(tuple(t * 1000 / hz for t in (sum(ticks), *ticks)))
                stage = "aggregate" if app == "general" else "transform"
                print(f"{app}/{fixture}: {count:,} input rows/items; {verified:,} output bytes checked", flush=True)
                for name, samples in metrics.items():
                    total, read, work, write = map(statistics.median, zip(*samples))
                    print(f"  {name:8} {total:8.3f} ms total  {read:8.3f} read  {work:8.3f} {stage}  {write:8.3f} report/write", flush=True)
                    if name in general_peers:
                        paired = statistics.median(peer[0] / sable[0]
                                                   for peer, sable in zip(samples, metrics["sable"]))
                        print(f"           {paired:.2f}x peer/Sable total (paired)", flush=True)
