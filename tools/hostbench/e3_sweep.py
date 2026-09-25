#!/usr/bin/env python3
"""PATHWAY.md E3 analysis: source-relative budget sweep over path_block CSV.

Reads the CSV emitted by pathway_probe (bx,by,c0,ok,direct_sse,full_sse,
direct_abs,full_abs) and reports the acceptance-versus-quality curve for a
per-block RGB-SSE budget: accept the direct candidate when its packed error is
at or below the budget, otherwise fall back to the full encoder.

  pathway_probe FILE 0 csv | python3 e3_sweep.py [LABEL]
"""
import sys

BUDGETS = [0, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 4096, 1 << 30]


def main():
    label = sys.argv[1] if len(sys.argv) > 1 else "corpus"
    rows = []
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        p = line.split(",")
        if len(p) != 8:
            continue
        bx, by, c0, ok, de, fe, dabs, fabs = p
        rows.append((int(ok), int(de), int(fe), int(dabs), int(fabs)))
    n = len(rows)
    if not n:
        print("no rows")
        return
    total_direct = sum(r[1] for r in rows)
    total_full = sum(r[2] for r in rows)
    print(f"corpus={label} blocks={n}")
    print(f"all-direct RGB_SSE={total_direct} MAE={sum(r[3] for r in rows)/(3*16*n):.4f}")
    print(f"all-full   RGB_SSE={total_full} MAE={sum(r[4] for r in rows)/(3*16*n):.4f}")
    print("budget,accept%,fallback%,RGB_SSE,MAE,vs_direct%,vs_full%")
    for b in BUDGETS:
        accepted = [r for r in rows if r[0] and r[1] <= b]
        sse = sum((r[1] if (r[0] and r[1] <= b) else r[2]) for r in rows)
        ab = sum((r[3] if (r[0] and r[1] <= b) else r[4]) for r in rows)
        acc = 100.0 * len(accepted) / n
        print(f"{b},{acc:.2f},{100-acc:.2f},{sse},{ab/(3*16*n):.4f},"
              f"{100.0*(sse-total_direct)/total_direct:+.2f},{100.0*(sse-total_full)/total_full:+.2f}")
    # Strict policy: only accept direct when it is no worse than the full fit.
    sse = sum((r[1] if r[1] <= r[2] else r[2]) for r in rows)
    ab = sum((r[3] if r[1] <= r[2] else r[4]) for r in rows)
    acc = 100.0 * sum(1 for r in rows if r[1] <= r[2]) / n
    print(f"strict(<=full),{acc:.2f},{100-acc:.2f},{sse},{ab/(3*16*n):.4f},"
          f"{100.0*(sse-total_direct)/total_direct:+.2f},{100.0*(sse-total_full)/total_full:+.2f}")


if __name__ == "__main__":
    main()
