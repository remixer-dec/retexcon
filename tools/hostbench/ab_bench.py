#!/usr/bin/env python3
"""Interleaved A/B wall-clock benchmark for the compressed-source pathway.

Alternates two retexcon binaries over the same inputs (A,B,B,A,...) so power and
thermal drift affect both builds equally, then reports the median wall time of
each. Absolute numbers are only meaningful within one invocation; never compare
across runs made under different power states or thermal conditions.

  ab_bench.py CONTROL_BIN TEST_BIN [REPS] [DATASET ...]

DATASET names select entries from the built-in list; with none, all run. The
inputs default under /tmp/opencode/pathway/e5 and /tmp/opencode/pathway.
"""
import argparse
import re
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

FIXTURES = {
    # name: (dds, mips, threads)
    "bc3-opaque-top": ("e5/bc3_opaque.dds", "top", 1),
    "bc3-constant-top": ("e5/bc3_constant.dds", "top", 1),
    "bc3-binary-top": ("e5/bc3_binary.dds", "top", 1),
    "bc3-smooth-top": ("e5/bc3_smooth.dds", "top", 1),
    "bc3-opaque-all": ("e5/bc3_opaque.dds", "all", 1),
    "big-bc1-top": ("big_rgba_bc1.dds", "top", 1),
    "big-bc2-top": ("e5/big_rgba_bc2.dds", "top", 1),
    "big-bc3-top": ("e5/big_rgba_bc3.dds", "top", 1),
    "big-bc3-top-4t": ("e5/big_rgba_bc3.dds", "top", 4),
}

ROOTS = [Path("/tmp/opencode/pathway"), Path("/tmp/opencode")]
WALL = re.compile(r"wall=([0-9.eE+-]+)s")
DIRECT = re.compile(r"accepted=(\d+) fallback=(\d+)")


def resolve(rel):
    for root in ROOTS:
        p = root / rel
        if p.exists():
            return p
    raise SystemExit(f"missing fixture: {rel}")


def run(binary, dds, mips, threads, outdir):
    cmd = [str(binary), str(dds), "--out-dir", str(outdir), "--mips", mips,
           "--quality", "balanced", "--threads", str(threads),
           "--targets", "astc4x4", "--force"]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(f"{binary} failed on {dds}:\n{proc.stderr}")
    m = WALL.search(proc.stderr)
    if not m:
        raise SystemExit(f"no wall in output:\n{proc.stderr}")
    d = DIRECT.search(proc.stderr)
    return float(m.group(1)), (int(d.group(1)), int(d.group(2))) if d else (0, 0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("control", type=Path)
    ap.add_argument("test", type=Path)
    ap.add_argument("reps", type=int, nargs="?", default=5)
    ap.add_argument("datasets", nargs="*", default=[])
    args = ap.parse_args()

    names = args.datasets or list(FIXTURES)
    for name in names:
        if name not in FIXTURES:
            raise SystemExit(f"unknown dataset {name}")
    with tempfile.TemporaryDirectory(prefix="ab-bench-") as tmp:
        outa, outb = Path(tmp) / "a", Path(tmp) / "b"
        outa.mkdir(); outb.mkdir()
        print(f"control={args.control}  test={args.test}  reps={args.reps}")
        print(f"{'dataset':<18} {'control ms':>12} {'test ms':>12} {'delta':>9}  direct")
        for name in names:
            rel, mips, threads = FIXTURES[name]
            dds = resolve(rel)
            ta, tb = [], []
            direct = (0, 0)
            run(args.control, dds, mips, threads, outa)  # warm
            run(args.test, dds, mips, threads, outb)
            for i in range(args.reps):
                order = [(args.control, ta, outa), (args.test, tb, outb)]
                if i % 2:
                    order.reverse()
                for binary, acc, outdir in order:
                    t, d = run(binary, dds, mips, threads, outdir)
                    acc.append(t)
                    if binary == args.test:
                        direct = d
            ma, mb = statistics.median(ta), statistics.median(tb)
            delta = (mb - ma) / ma * 100 if ma else 0
            print(f"{name:<18} {ma*1e3:12.2f} {mb*1e3:12.2f} {delta:+8.1f}%  "
                  f"accept={direct[0]} fallback={direct[1]}")


if __name__ == "__main__":
    main()
