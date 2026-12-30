#!/usr/bin/env python3
"""Summarize Exp A6 (Same-Trace, Same-RAM-Budget Kernel zswap vs uffd Chunk Sweep)."""

import argparse
import collections
import glob
import json
import os
import statistics
import sys


def med(vals):
    return statistics.median(vals) if vals else 0.0


def fmt_range(vals, fmt="{:,.0f}"):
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

    by_wl = collections.defaultdict(lambda: collections.defaultdict(list))
    env_info = None
    for path in load_files(args.results_dir, args.manifest):
        with open(path) as f:
            d = json.load(f)
        if not isinstance(d, dict) or d.get("exp") != "a6":
            continue
        if env_info is None and isinstance(d.get("group_config"), dict):
            env_info = d["group_config"].get("env")
        by_wl[d["workload"]][d["case_tag"]].append(d)

    print("# Exp A6: Same-Trace Same-Budget Kernel `zswap_lz4` vs Userspace `uffd` Chunk Sweep\n")
    if env_info:
        print(
            f"> Env: kernel=`{env_info.get('kernel')}` · governor=`{env_info.get('governor')}` · "
            f"no_turbo=`{env_info.get('no_turbo')}` · THP=`{env_info.get('thp')}`\n"
        )

    for wl in ("seq_scan", "block_16k", "rand_zipf"):
        if wl not in by_wl:
            continue
        print(f"## Workload: `{wl}`\n")
        print("| Config | N | Ops/s Median (Min–Max) | P50 / P90 / P99 (µs) | Faults-In | Evicts | Chunk Util | Pool Ratio | Extra (zswpin / swap_ra_hit) | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- | ---: |")

        rows = []
        for tag, items in by_wl[wl].items():
            r0 = items[0]
            if r0["backend"] == "kernel":
                sort_key = (0, r0.get("page_cluster", 0), 0)
                label = f"`kernel zswap_lz4 (pc={r0.get('page_cluster', 0)})`"
            else:
                w_ord = 1 if r0["wait"] == "blocking_poll" else 2
                sort_key = (w_ord, r0["chunk_pages"], 0)
                label = f"`uffd {r0['wait']} cp={r0['chunk_pages']} ({r0['chunk_pages']*4}KB)`"
            rows.append((sort_key, label, items))

        for _, label, items in sorted(rows):
            r0 = items[0]
            if r0["backend"] == "kernel":
                fi = f"{med([x['majflt'] for x in items]):,.0f} (maj)"
                ev = "-"
                cu = "-"
                pr = "-"
                zswpin = med([x.get("vmstat_delta", {}).get("zswpin", 0) for x in items])
                ra = med([x.get("vmstat_delta", {}).get("swap_ra", 0) for x in items])
                rah = med([x.get("vmstat_delta", {}).get("swap_ra_hit", 0) for x in items])
                extra = f"zswpin={zswpin:,.0f}, ra={ra:,.0f}/{rah:,.0f}"
            else:
                fi = f"{med([x['faults_in'] for x in items]):,.0f}"
                ev = f"{med([x['evicts_out'] for x in items]):,.0f}"
                cu = f"{med([x['chunk_utilization'] for x in items])*100:.1f}%"
                pr = f"{med([x['pool_ratio'] for x in items]):.2f}×"
                res_mb = med([x["final_resident_mb"] for x in items])
                pool_mb = med([x["final_pool_mb"] for x in items])
                extra = f"res={res_mb:.1f}M, pool={pool_mb:.1f}M"

            print(
                f"| {label} | {len(items)} "
                f"| {fmt_range([x['ops_per_sec'] for x in items])} "
                f"| {med([x['latency_us']['p50'] for x in items]):.2f} / {med([x['latency_us']['p90'] for x in items]):.2f} / {med([x['latency_us']['p99'] for x in items]):.2f} "
                f"| {fi} | {ev} | {cu} | {pr} | {extra} | {sum(x['checksum_errors'] for x in items)} |"
            )
        print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
