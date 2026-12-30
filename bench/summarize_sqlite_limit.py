#!/usr/bin/env python3
"""Summarize N-22 SQLite 16KB/32KB uffd Extreme Performance Benchmark outputs."""

import argparse
import collections
import glob
import json
import os
import statistics


def med(vals):
    return statistics.median(vals) if vals else 0.0


def fmt_range(vals, fmt="{:,.1f}"):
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
        if not isinstance(d, dict) or d.get("exp") != "n22_sqlite":
            continue
        if env_info is None and isinstance(d.get("group_config"), dict):
            env_info = d["group_config"].get("env")
        by_wl[d["workload"]][d["case_tag"]].append(d)

    print("# N-22: SQLite 16KB Page Cache — Direction A (`uffd`) Extreme Performance Summary\n")
    if env_info:
        print(
            f"> Env: kernel=`{env_info.get('kernel')}` · governor=`{env_info.get('governor')}` · "
            f"no_turbo=`{env_info.get('no_turbo')}` · THP=`{env_info.get('thp')}`\n"
        )

    order = [
        "kernel_pc0",
        "kernel_pc3",
        "uffd_cross_lz4",
        "uffd_sigbus_lz4",
        "uffd_sigbus_zstd",
        "ablate_no_async",
        "ablate_no_clean_skip",
    ]

    for wl in ("w1_scan", "w2_range", "w3_oltp", "w4_zipf"):
        if wl not in by_wl:
            continue
        print(f"## Workload: `{wl}`\n")
        print("| Config | N | QPS Median (Min–Max) | P50 / P90 / P99 (µs) | Faults / MajFlt | Clean-Skip | Pool Ratio (Res/Pool MB) | pswp (in/out) | Integrity |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | :--- | ---: | ---: |")

        def sort_key(tag):
            for idx, key in enumerate(order):
                if key in tag:
                    return idx
            return 99

        for tag in sorted(by_wl[wl].keys(), key=sort_key):
            items = by_wl[wl][tag]
            r0 = items[0]
            short = tag.replace(f"n22__", "").replace(f"__{wl}", "")
            pswp_in = sum(x.get("vmstat_delta", {}).get("pswpin", 0) for x in items)
            pswp_out = sum(x.get("vmstat_delta", {}).get("pswpout", 0) for x in items)
            ok_cnt = sum(1 for x in items if x.get("integrity_ok") and x.get("handler_errors", 0) == 0)

            if r0["backend"] == "kernel":
                flt = f"{med([x['majflt'] for x in items]):,.0f} (maj)"
                cs = "-"
                zswpin = med([x.get("vmstat_delta", {}).get("zswpin", 0) for x in items])
                pr = f"zswpin={zswpin:,.0f}"
            else:
                flt = f"{med([x['faults_in'] for x in items]):,.0f}"
                cs = f"{med([x['clean_skip_ratio'] for x in items])*100:.1f}%"
                pr = (
                    f"{med([x['pool_ratio'] for x in items]):.2f}× "
                    f"({med([x['final_resident_mb'] for x in items]):.0f}M/{med([x['final_pool_mb'] for x in items]):.0f}M)"
                )

            print(
                f"| `{short}` | {len(items)} "
                f"| {fmt_range([x['qps'] for x in items])} "
                f"| {med([x['latency_us']['p50'] for x in items]):.1f} / {med([x['latency_us']['p90'] for x in items]):.1f} / {med([x['latency_us']['p99'] for x in items]):.1f} "
                f"| {flt} | {cs} | {pr} | {pswp_in}/{pswp_out} | {ok_cnt}/{len(items)} |"
            )
        print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
