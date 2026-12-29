#!/usr/bin/env python3
"""Summarize Direction A (userfaultfd) overhead anatomy JSON outputs (Exp A1-A5)."""

import argparse
import collections
import glob
import json
import os
import statistics
import sys


def med(vals):
    return statistics.median(vals) if vals else 0.0


def fmt_range(vals, fmt="{:.2f}"):
    if not vals:
        return "-"
    if len(vals) == 1:
        return fmt.format(vals[0])
    return f"{fmt.format(med(vals))} ({fmt.format(min(vals))}–{fmt.format(max(vals))})"


def load_files(results_dir: str, manifest: str | None):
    if manifest:
        paths = []
        with open(manifest) as f:
            for line in f:
                raw = line.strip()
                if not raw:
                    continue
                p = raw if os.path.isabs(raw) else os.path.join(results_dir, raw)
                if not os.path.isfile(p):
                    raise FileNotFoundError(f"Manifest entry missing: {p}")
                paths.append(p)
        return paths
    return sorted(glob.glob(os.path.join(results_dir, "*.json")))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("results_dir")
    parser.add_argument("--manifest", default=None)
    args = parser.parse_args()

    by_exp = collections.defaultdict(lambda: collections.defaultdict(list))
    for path in load_files(args.results_dir, args.manifest):
        with open(path) as f:
            d = json.load(f)
        exp = d.get("exp")
        if exp not in ("a1", "a2", "a3", "a4", "a5"):
            continue
        by_exp[exp][d.get("case_tag", os.path.basename(path))].append(d)

    print("# Direction A (userfaultfd) Overhead Anatomy Summary\n")

    # Exp A1
    if "a1" in by_exp:
        items = [r for grp in by_exp["a1"].values() for r in grp]
        print(f"## Exp A1: Registration & Resident Hot-Path Tax (N={len(items)})\n")
        print(
            f"- `UFFDIO_REGISTER` (1×512 MiB): **{med([r['registration_us']['single_512m_register'] for r in items]):.1f} µs** · "
            f"`UNREGISTER`: **{med([r['registration_us']['single_512m_unregister'] for r in items]):.1f} µs**"
        )
        print(
            f"- `UFFDIO_REGISTER` (128×4 MiB): **{med([r['registration_us']['multi_128x4m_register'] for r in items]):.1f} µs** · "
            f"`UNREGISTER`: **{med([r['registration_us']['multi_128x4m_unregister'] for r in items]):.1f} µs**\n"
        )
        print("| Variant | Read Ops/s | Read P50/P99 (µs) | First-Write Ops/s | First-Write P50/P99 (µs) | Steady-Write Ops/s | Steady-Write P50/P99 (µs) | MajFlt | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for idx, vname in enumerate(("mmap_plain", "uffd_missing", "uffd_wp_async")):
            vs = [r["hot_path"][idx] for r in items]
            print(
                f"| `{vname}` | {med([x['read_ops_s'] for x in vs]):,.0f} "
                f"| {med([x['read_p50_us'] for x in vs]):.2f} / {med([x['read_p99_us'] for x in vs]):.2f} "
                f"| {med([x['first_write_ops_s'] for x in vs]):,.0f} "
                f"| {med([x['first_write_p50_us'] for x in vs]):.2f} / {med([x['first_write_p99_us'] for x in vs]):.2f} "
                f"| {med([x['steady_write_ops_s'] for x in vs]):,.0f} "
                f"| {med([x['steady_write_p50_us'] for x in vs]):.2f} / {med([x['steady_write_p99_us'] for x in vs]):.2f} "
                f"| {med([x['majflt'] for x in vs]):.0f} | {sum(x['checksum_errors'] for x in vs)} |"
            )
        print()

    # Exp A2
    if "a2" in by_exp:
        print("## Exp A2: Single-Page Fault 4-Stage Breakdown (Median across Repeats)\n")
        print("| Mode | Wait Policy | N | Total P50 (µs) (Min–Max) | Total P99 (µs) | T_notify P50 (µs) | T_resolve P50 (µs) | T_resume P50 (µs) | Err |")
        print("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for tag in sorted(by_exp["a2"].keys()):
            items = by_exp["a2"][tag]
            r0 = items[0]
            print(
                f"| `{r0['mode']}` | `{r0['wait']}` | {len(items)} "
                f"| {fmt_range([x['t_total_us']['p50'] for x in items])} "
                f"| {med([x['t_total_us']['p99'] for x in items]):.2f} "
                f"| {med([x['t_notify_us']['p50'] for x in items]):.2f} "
                f"| {med([x['t_resolve_us']['p50'] for x in items]):.2f} "
                f"| {med([x['t_resume_us']['p50'] for x in items]):.2f} "
                f"| {sum(x['checksum_errors'] for x in items)} |"
            )
        print()

    # Exp A3
    if "a3" in by_exp:
        print("## Exp A3: Multi-Page Chunk Recovery & LZ4 Amortization (busy_poll_pinned)\n")
        print("| Mode | LZ4 | Chunk | N | Chunk LZ4 Ratio | Chunk P50 (µs) | Per-Page P50 (µs) | Per-Page Mean (µs) | Effective BW (MB/s) | Err |")
        print("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        a3_rows = []
        for tag, items in by_exp["a3"].items():
            r0 = items[0]
            a3_rows.append((r0["mode"], r0["with_lz4"], r0["chunk_pages"], items))
        for mode, lz4, cp, items in sorted(a3_rows):
            ratio_s = f"{med([x['chunk_lz4_ratio'] for x in items]):.2f}×" if lz4 else "-"
            print(
                f"| `{mode}` | {'yes' if lz4 else 'no'} | {cp} ({cp*4}KB) | {len(items)} | {ratio_s} "
                f"| {med([x['chunk_p50_us'] for x in items]):.2f} "
                f"| {med([x['per_page_p50_us'] for x in items]):.2f} "
                f"| {med([x['per_page_mean_us'] for x in items]):.2f} "
                f"| {med([x['effective_bw_mb_s'] for x in items]):,.1f} "
                f"| {sum(x['checksum_errors'] for x in items)} |"
            )
        print()

    # Exp A4
    if "a4" in by_exp:
        print("## Exp A4: madvise(MADV_DONTNEED) TLB Shootdown & PAGEMAP_SCAN\n")
        print("### Part 1: `madvise(MADV_DONTNEED)` Batch Size × Active Threads\n")
        print("| Threads | Batch Pages | N | Total (ms / 64MiB) | Per-Page (µs) | Batch P50 (µs) | Batch P99 (µs) |")
        print("| ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        madv_rows = []
        scan_by_dirty = collections.defaultdict(list)
        for tag, items in by_exp["a4"].items():
            r0 = items[0]
            if r0["pagemap_scan"]["dirty_pct"] == 50:
                madv_rows.append((r0["threads"], r0["batch_pages"], items))
            if r0["threads"] == 1 and r0["batch_pages"] == 64:
                scan_by_dirty[r0["pagemap_scan"]["dirty_pct"]].extend(items)
        for t, bp, items in sorted(madv_rows):
            print(
                f"| {t} | {bp} ({bp*4}KB) | {len(items)} "
                f"| {med([x['madvise']['total_us']/1000.0 for x in items]):.2f} "
                f"| {med([x['madvise']['per_page_us'] for x in items]):.3f} "
                f"| {med([x['madvise']['batch_p50_us'] for x in items]):.2f} "
                f"| {med([x['madvise']['batch_p99_us'] for x in items]):.2f} |"
            )
        print("\n### Part 2: `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN` (512 MiB / 131,072 pages)\n")
        print("| Dirty % | N | Expected Dirty | Found Dirty | Scan Time (ms) | µs / 1K pages |")
        print("| ---: | ---: | ---: | ---: | ---: | ---: |")
        for dp in sorted(scan_by_dirty.keys()):
            items = scan_by_dirty[dp]
            print(
                f"| {dp}% | {len(items)} "
                f"| {items[0]['pagemap_scan']['expected_dirty']:,} "
                f"| {med([x['pagemap_scan']['written_pages_found'] for x in items]):,.0f} "
                f"| {med([x['pagemap_scan']['scan_ms'] for x in items]):.2f} "
                f"| {med([x['pagemap_scan']['us_per_1k_pages'] for x in items]):.2f} |"
            )
        print()

    # Exp A5
    if "a5" in by_exp:
        print("## Exp A5: Multi-Threaded Concurrent Fault Scaling (`UFFDIO_MOVE`)\n")
        print("| Topology | Threads | N | Faults/s Median (Min–Max) | P50 (µs) | P99 (µs) | P99.9 (µs) | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        a5_rows = []
        for tag, items in by_exp["a5"].items():
            r0 = items[0]
            a5_rows.append((r0["topology"], r0["threads"], items))
        for topo, t, items in sorted(a5_rows):
            print(
                f"| `{topo}` | {t} | {len(items)} "
                f"| {fmt_range([x['faults_per_sec'] for x in items], '{:,.0f}')} "
                f"| {med([x['p50_us'] for x in items]):.2f} "
                f"| {med([x['p99_us'] for x in items]):.2f} "
                f"| {med([x['p999_us'] for x in items]):.2f} "
                f"| {sum(x['checksum_errors'] for x in items)} |"
            )
        print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
