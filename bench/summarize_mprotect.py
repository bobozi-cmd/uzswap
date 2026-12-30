#!/usr/bin/env python3
"""Summarize Direction B (mprotect + SIGSEGV) probe results (Exp B1-B4)."""

import argparse
import collections
import glob
import json
import os
import statistics


def med(vals):
    return statistics.median(vals) if vals else 0.0


def load_files(results_dir: str, manifest: str | None):
    if manifest:
        paths = []
        with open(manifest) as f:
            for line in f:
                raw = line.strip()
                if not raw:
                    continue
                paths.append(raw if os.path.isabs(raw) else os.path.join(results_dir, raw))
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
        if exp in ("b1", "b2", "b3", "b4"):
            by_exp[exp][d["case_tag"]].append(d)

    print("# Direction B (`mprotect + SIGSEGV`) Overhead & Scaling Summary\n")

    if "b1" in by_exp:
        print("## Exp B1: Single-Page `SIGSEGV + mprotect` Breakdown\n")
        print("| Mode | N | Total P50 (µs) | With-Verify P50 (µs) | P99 (µs) | T_notify | T_resolve | T_resume | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for tag in sorted(by_exp["b1"]):
            xs = by_exp["b1"][tag]
            print(
                f"| `{xs[0]['mode']}` | {len(xs)} "
                f"| {med([x['t_total_us']['p50'] for x in xs]):.2f} "
                f"| {med([x['t_with_verify_us']['p50'] for x in xs]):.2f} "
                f"| {med([x['t_total_us']['p99'] for x in xs]):.2f} "
                f"| {med([x['t_notify_us']['p50'] for x in xs]):.2f} "
                f"| {med([x['t_resolve_us']['p50'] for x in xs]):.2f} "
                f"| {med([x['t_resume_us']['p50'] for x in xs]):.2f} "
                f"| {sum(x['checksum_errors'] for x in xs)} |"
            )
        print()

    if "b2" in by_exp:
        print("## Exp B2: VMA Splitting Wall & `/proc/self/maps` Explosion\n")
        print("| Target Split VMAs | Actual Process VMAs | N | Evict `mprotect` P50/P99 (µs) | Fault `SIGSEGV` P50/P99 (µs) | Err |")
        print("| ---: | ---: | ---: | ---: | ---: | ---: |")
        rows = sorted([(xs[0]["target_vmas"], xs) for xs in by_exp["b2"].values()])
        for tv, xs in rows:
            print(
                f"| {tv:,} | {med([x['actual_process_vmas'] for x in xs]):,.0f} | {len(xs)} "
                f"| {med([x['evict_mprotect_p50_us'] for x in xs]):.2f} / {med([x['evict_mprotect_p99_us'] for x in xs]):.2f} "
                f"| {med([x['fault_sigsegv_p50_us'] for x in xs]):.2f} / {med([x['fault_sigsegv_p99_us'] for x in xs]):.2f} "
                f"| {sum(x['checksum_errors'] for x in xs)} |"
            )
        print()

    if "b3" in by_exp:
        print("## Exp B3: Multi-Threaded Concurrent Fault Scaling (`mmap_write_lock`)\n")
        print("| Threads | N | Faults/s Median | Faults/CPU-s | CPU U/S (ms) | Vol/Invol CSW | P50 / P99 (µs) | Err |")
        print("| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        rows = sorted([(xs[0]["threads"], xs) for xs in by_exp["b3"].values()])
        for t, xs in rows:
            print(
                f"| {t} | {len(xs)} | {med([x['faults_per_sec'] for x in xs]):,.0f} "
                f"| {med([x['faults_per_cpu_s'] for x in xs]):,.0f} "
                f"| {med([x['user_ms'] for x in xs]):.1f}/{med([x['sys_ms'] for x in xs]):.1f} "
                f"| {med([x['nvcsw'] for x in xs]):,.0f}/{med([x['nivcsw'] for x in xs]):,.0f} "
                f"| {med([x['p50_us'] for x in xs]):.2f} / {med([x['p99_us'] for x in xs]):.2f} "
                f"| {sum(x['checksum_errors'] for x in xs)} |"
            )
        print()

    if "b4" in by_exp:
        print("## Exp B4: Fixed-64MiB Multi-Page Chunk + LZ4 Recovery\n")
        print("| Chunk | N | LZ4 Ratio | First-Byte P50/P99 (µs) | Amortized Full-Chunk P50 (µs) | End-to-End BW (MB/s) | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
        rows = sorted([(xs[0]["chunk_pages"], xs) for xs in by_exp["b4"].values()])
        for cp, xs in rows:
            print(
                f"| {cp} ({cp*4}KB) | {len(xs)} | {med([x['lz4_ratio'] for x in xs]):.3f}× "
                f"| {med([x['first_byte_p50_us'] for x in xs]):.2f} / {med([x['first_byte_p99_us'] for x in xs]):.2f} "
                f"| {med([x['per_page_full_util_p50_us'] for x in xs]):.2f} "
                f"| {med([x['end_to_end_bw_mb_s'] for x in xs]):,.1f} "
                f"| {sum(x['checksum_errors'] for x in xs)} |"
            )
        print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
