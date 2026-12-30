#!/usr/bin/env python3
"""Summarize Direction C (ublk userspace compressed swap) benchmark results (Exp C2-C3)."""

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

    by_c2 = collections.defaultdict(list)
    by_c3 = collections.defaultdict(lambda: collections.defaultdict(list))

    for path in load_files(args.results_dir, args.manifest):
        with open(path) as f:
            d = json.load(f)
        if d.get("exp") == "c2":
            by_c2[d["case_tag"]].append(d)
        elif d.get("exp") == "c3":
            by_c3[d["workload"]][d["case_tag"]].append(d)

    print("# Direction C (`ublk` Userspace Compressed Swap) Benchmark Summary\n")

    if by_c2:
        print("## Exp C2: Isolated Single-Page Swap-In Latency (`uzswap_fault_probe`, 2.3 GHz)\n")
        print("| Profile | page-cluster | N | Fault-In P50 (µs) | P90 (µs) | P99 (µs) | Resident P50 (µs) | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for tag in sorted(by_c2):
            xs = by_c2[tag]
            r0 = xs[0]
            print(
                f"| `{r0['profile']}` | {r0['page_cluster']} | {len(xs)} "
                f"| {med([x['fault_in_probe']['p50_us'] for x in xs]):.2f} "
                f"| {med([x['fault_in_probe']['p90_us'] for x in xs]):.2f} "
                f"| {med([x['fault_in_probe']['p99_us'] for x in xs]):.2f} "
                f"| {med([x['resident_probe']['p50_us'] for x in xs]):.2f} "
                f"| {sum(x.get('checksum_errors', 0) for x in xs)} |"
            )
        print()

    for wl in ("seq_rw", "rand_zipf"):
        if wl not in by_c3:
            continue
        print(f"## Exp C3: End-to-End `{wl}` (256 MiB WS / 160 MiB Cgroup, 2.3 GHz)\n")
        print("| Profile | page-cluster | N | Ops/s Median | P50 / P99 (µs) | MajFlt | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for tag in sorted(by_c3[wl]):
            xs = by_c3[wl][tag]
            r0 = xs[0]
            print(
                f"| `{r0['profile']}` | {r0['page_cluster']} | {len(xs)} "
                f"| {med([x['ops_per_sec'] for x in xs]):,.0f} "
                f"| {med([x['app_op_latency_us']['p50'] for x in xs]):.2f} / {med([x['app_op_latency_us']['p99'] for x in xs]):.2f} "
                f"| {med([x['rusage']['majflt'] for x in xs]):,.0f} "
                f"| {sum(x.get('checksum_errors', 0) for x in xs)} |"
            )
        print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
