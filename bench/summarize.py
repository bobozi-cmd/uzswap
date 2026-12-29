#!/usr/bin/env python3
"""Summarize repeated uzswap_bench and uzswap_fault_probe JSON outputs into Markdown."""

import collections
import glob
import json
import os
import statistics
import sys


PROFILE_ORDER = {
    "native_ram": 0,
    "zswap_lz4": 1,
    "zswap_lzo": 2,
    "zswap_zstd": 3,
    "disk_swap": 4,
}


def med(vals):
    return statistics.median(vals) if vals else 0.0


def fmt_range(vals, fmt="{:,.0f}"):
    if not vals:
        return "-"
    if len(vals) == 1:
        return fmt.format(vals[0])
    return f"{fmt.format(med(vals))} ({fmt.format(min(vals))}–{fmt.format(max(vals))})"


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <results_dir>", file=sys.stderr)
        return 2

    result_dir = sys.argv[1]
    bench_groups = collections.defaultdict(list)
    probe_groups = collections.defaultdict(list)

    for path in sorted(glob.glob(os.path.join(result_dir, "*.json"))):
        with open(path) as f:
            d = json.load(f)
        if d.get("kind") == "fault_probe" or os.path.basename(path).startswith("fault_probe__"):
            key = (d.get("pattern", ""), d.get("profile", ""))
            probe_groups[key].append(d)
        else:
            key = (
                d.get("workload", ""),
                d.get("pattern", ""),
                d.get("threads", 1),
                d.get("profile", ""),
            )
            bench_groups[key].append(d)

    if not bench_groups and not probe_groups:
        print(f"No JSON files found in {result_dir}", file=sys.stderr)
        return 1

    print("# Kernel Baseline Benchmark Summary\n")

    if bench_groups:
        sample = next(iter(bench_groups.values()))[0]
        print(
            f"- Working set: `{sample.get('working_set_mb')} MiB`, "
            f"Zipf alpha: `{sample.get('zipf_alpha')}`, "
            f"Groups: `{len(bench_groups)}`\n"
        )
        print("## Application Page-Access Workload Summary (Median across Repeats)\n")
        print(
            "> Latency columns report **end-to-end application page-access latency** "
            "(combining resident hits, lock wait, checksum, and faults). "
            "Isolated single-page fault-in latency is reported separately below.\n"
        )
        print(
            "| Workload | Pattern | T | Profile | Mem | N | Ops | Elapsed (ms) | "
            "Ops/s Median (Min–Max) | App P50 (µs) | App P99 (µs) | App P99.9 (µs) | "
            "MajFlt | zswpin | pswpin | Peak Pool (MiB) | Pool Ratio | Err |"
        )
        print(
            "| :--- | :--- | ---: | :--- | :--- | ---: | ---: | ---: | "
            "---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
        )

        sorted_keys = sorted(
            bench_groups.keys(),
            key=lambda k: (k[0], k[1], k[2], PROFILE_ORDER.get(k[3], 99), k[3]),
        )
        for key in sorted_keys:
            items = bench_groups[key]
            w, pat, t, prof = key
            ops_set = sorted({r.get("ops", 0) for r in items})
            ops_str = str(ops_set[0]) if len(ops_set) == 1 else "MIXED"
            elapsed_vals = [r.get("elapsed_ms", 0.0) for r in items]
            ops_s_vals = [r.get("ops_per_sec", 0.0) for r in items]
            lats = [r.get("app_op_latency_us", r.get("latency_us", {})) for r in items]
            majflts = [r.get("rusage", {}).get("majflt", 0) for r in items]
            zswpins = [r.get("kernel_vmstat_delta", {}).get("zswpin", 0) for r in items]
            pswpins = [r.get("kernel_vmstat_delta", {}).get("pswpin", 0) for r in items]
            pool_mbs = [
                r.get("zswap_pool_peaks", {}).get("peak_pool_total_size", 0) / (1024.0 * 1024.0)
                for r in items
            ]
            ratios = [r.get("effective_pool_ratio") for r in items if r.get("effective_pool_ratio")]
            errs = sum(r.get("checksum_errors", 0) for r in items)

            pool_str = f"{med(pool_mbs):.1f}" if max(pool_mbs) > 0 else "-"
            ratio_str = f"{med(ratios):.2f}×" if ratios else "-"

            print(
                f"| {w} | {pat} | {t} | `{prof}` | {items[0].get('mem_limit')} "
                f"| {len(items)} | {ops_str} | {med(elapsed_vals):.1f} "
                f"| {fmt_range(ops_s_vals)} "
                f"| {med([x.get('p50', 0.0) for x in lats]):.2f} "
                f"| {med([x.get('p99', 0.0) for x in lats]):.2f} "
                f"| {med([x.get('p999', 0.0) for x in lats]):.2f} "
                f"| {med(majflts):,.0f} | {med(zswpins):,.0f} | {med(pswpins):,.0f} "
                f"| {pool_str} | {ratio_str} | {errs} |"
            )

    if probe_groups:
        print("\n## Controlled Single-Page Resident vs Fault-In Latency Probe (`mincore`-verified)\n")
        print(
            "| Pattern | Profile | N | Resident P50 (µs) | Resident P99 (µs) | "
            "Fault-In Samples | Fault-In P50 (µs) | Fault-In P90 (µs) | "
            "Fault-In P99 (µs) | Fault-In P99.9 (µs) | zswpin | pswpin | Err |"
        )
        print(
            "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
        )
        for key in sorted(probe_groups.keys(), key=lambda k: (k[0], PROFILE_ORDER.get(k[1], 99), k[1])):
            items = probe_groups[key]
            pat, prof = key
            res_p50 = [r["resident_probe"]["p50_us"] for r in items]
            res_p99 = [r["resident_probe"]["p99_us"] for r in items]
            flt_n = [r["fault_in_probe"]["samples"] for r in items]
            flt_p50 = [r["fault_in_probe"]["p50_us"] for r in items]
            flt_p90 = [r["fault_in_probe"]["p90_us"] for r in items]
            flt_p99 = [r["fault_in_probe"]["p99_us"] for r in items]
            flt_p999 = [r["fault_in_probe"]["p999_us"] for r in items]
            zswpin = [r.get("kernel_vmstat_delta", {}).get("zswpin", 0) for r in items]
            pswpin = [r.get("kernel_vmstat_delta", {}).get("pswpin", 0) for r in items]
            errs = sum(r.get("checksum_errors", 0) for r in items)

            print(
                f"| {pat} | `{prof}` | {len(items)} "
                f"| {med(res_p50):.2f} | {med(res_p99):.2f} "
                f"| {med(flt_n):,.0f} | {med(flt_p50):.2f} | {med(flt_p90):.2f} "
                f"| {med(flt_p99):.2f} | {med(flt_p999):.2f} "
                f"| {med(zswpin):,.0f} | {med(pswpin):,.0f} | {errs} |"
            )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
