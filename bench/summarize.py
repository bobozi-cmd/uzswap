#!/usr/bin/env python3
"""Summarize uzswap_bench JSON outputs into a Markdown comparison table."""

import glob
import json
import os
import sys


PROFILE_ORDER = {
    "native_ram": 0,
    "zswap_lz4": 1,
    "zswap_lzo": 2,
    "zswap_zstd": 3,
    "disk_swap": 4,
}


def load_results(result_dir: str):
    rows = []
    for path in sorted(glob.glob(os.path.join(result_dir, "*.json"))):
        with open(path) as f:
            rows.append(json.load(f))
    rows.sort(
        key=lambda r: (
            r.get("workload", ""),
            r.get("pattern", ""),
            r.get("threads", 1),
            PROFILE_ORDER.get(r.get("profile", ""), 99),
            r.get("profile", ""),
        )
    )
    return rows


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <results_dir>", file=sys.stderr)
        return 2

    result_dir = sys.argv[1]
    rows = load_results(result_dir)
    if not rows:
        print(f"No JSON files found in {result_dir}", file=sys.stderr)
        return 1

    print("# Kernel Baseline Benchmark Summary\n")
    first = rows[0]
    print(
        f"- Working set: `{first.get('working_set_mb')} MiB`, "
        f"Zipf alpha: `{first.get('zipf_alpha')}`, "
        f"Total cases: `{len(rows)}`\n"
    )
    print(
        "| Workload | Pattern | T | Profile | Mem Limit | Ops/s | BW (MB/s) | "
        "P50 (µs) | P99 (µs) | P99.9 (µs) | MajFlt | zswpin | zswpout | pswpin | Err |"
    )
    print(
        "| :--- | :--- | ---: | :--- | :--- | ---: | ---: | "
        "---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
    )

    for r in rows:
        lat = r.get("latency_us", {})
        ru = r.get("rusage", {})
        vm = r.get("kernel_vmstat_delta", {})
        print(
            f"| {r.get('workload')} "
            f"| {r.get('pattern')} "
            f"| {r.get('threads')} "
            f"| `{r.get('profile')}` "
            f"| {r.get('mem_limit')} "
            f"| {r.get('ops_per_sec', 0.0):,.0f} "
            f"| {r.get('bandwidth_mb_s', 0.0):,.1f} "
            f"| {lat.get('p50', 0.0):.2f} "
            f"| {lat.get('p99', 0.0):.2f} "
            f"| {lat.get('p999', 0.0):.2f} "
            f"| {ru.get('majflt', 0):,} "
            f"| {vm.get('zswpin', 0):,} "
            f"| {vm.get('zswpout', 0):,} "
            f"| {vm.get('pswpin', 0):,} "
            f"| {r.get('checksum_errors', 0)} |"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
