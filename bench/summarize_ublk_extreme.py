#!/usr/bin/env python3
"""Summarize Direction C Extreme (ublk v2 4Q+Spin) & LLM BF16 Offloading benchmarks."""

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

    s1_fault = collections.defaultdict(list)
    s1_mt = collections.defaultdict(lambda: collections.defaultdict(list))
    s2_llm = collections.defaultdict(lambda: collections.defaultdict(list))

    for path in load_files(args.results_dir, args.manifest):
        with open(path) as f:
            d = json.load(f)
        suite = d.get("suite")
        if suite == "s1_fault":
            s1_fault[d["case_tag"]].append(d)
        elif suite == "s1_mt":
            s1_mt[d["workload"]][d["case_tag"]].append(d)
        elif suite == "s2_llm":
            s2_llm[d["workload"]][d["case_tag"]].append(d)

    print("# Direction C Extreme (`ublk v2` 4Q+Spin) & LLM BF16 Offloading Summary\n")

    if s1_fault:
        print("## Suite 1a: Single-Page Swap-In (`uzswap_fault_probe`, 2.3 GHz)\n")
        print("| Profile | pc | N | Fault-In P50 (µs) | P90 (µs) | P99 (µs) | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for tag in sorted(s1_fault):
            xs = s1_fault[tag]
            r0 = xs[0]
            print(
                f"| `{r0['profile']}` | {r0['page_cluster']} | {len(xs)} "
                f"| {med([x['fault_in_probe']['p50_us'] for x in xs]):.2f} "
                f"| {med([x['fault_in_probe']['p90_us'] for x in xs]):.2f} "
                f"| {med([x['fault_in_probe']['p99_us'] for x in xs]):.2f} "
                f"| {sum(x.get('checksum_errors', 0) for x in xs)} |"
            )
        print()

    for wl in ("seq_rw", "mt_zipf"):
        if wl not in s1_mt:
            continue
        print(f"## Suite 1b: 4-Thread `{wl}` (256 MiB WS / 160 MiB Cgroup, 2.3 GHz)\n")
        print("| Profile | pc | N | Ops/s Median | P50 / P99 (µs) | MajFlt | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for tag in sorted(s1_mt[wl]):
            xs = s1_mt[wl][tag]
            r0 = xs[0]
            print(
                f"| `{r0['profile']}` | {r0['page_cluster']} | {len(xs)} "
                f"| {med([x['ops_per_sec'] for x in xs]):,.0f} "
                f"| {med([x['app_op_latency_us']['p50'] for x in xs]):.2f} / {med([x['app_op_latency_us']['p99'] for x in xs]):.2f} "
                f"| {med([x['rusage']['majflt'] for x in xs]):,.0f} "
                f"| {sum(x.get('checksum_errors', 0) for x in xs)} |"
            )
        print()

    # Print BF16 tensor compression ratios from first LLM entry
    printed_ratios = False
    for wl in ("kv_attn", "moe_gemv"):
        if wl not in s2_llm:
            continue
        if not printed_ratios:
            first = next(iter(s2_llm[wl].values()))[0]
            print(
                f"## Suite 2: Authentic BF16 LLM Offloading (512 MiB Tensors / 320 MiB Cgroup, 4T)\n\n"
                f"- Measured BF16 Tensor Compression Ratios (100% Bit-Exact): "
                f"raw LZ4 = **`{first['raw_lz4_ratio']:.3f}×`** · "
                f"BF16-shuffled LZ4 = **`{first['bf16_shuf_lz4_ratio']:.3f}×`** · "
                f"BF16-shuffled Zstd-1 = **`{first['bf16_shuf_zstd_ratio']:.3f}×`**\n"
            )
            printed_ratios = True
        print(f"### LLM Workload: `{wl}`\n")
        print("| Profile | N | Tokens/s Median | Effective BW (GB/s) | Step P50 / P99 (ms) | MajFlt | pswp (in/out) | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        order = ["kernel_zswap_p20", "kernel_zswap_p50", "ublk_4q_raw_lz4", "ublk_4q_bf16_lz4", "ublk_4q_bf16_zstd"]
        def sk(t):
            for i, k in enumerate(order):
                if k in t:
                    return i
            return 99
        for tag in sorted(s2_llm[wl], key=sk):
            xs = s2_llm[wl][tag]
            r0 = xs[0]
            pi = med([x.get("vmstat_delta", {}).get("pswpin", 0) for x in xs])
            po = med([x.get("vmstat_delta", {}).get("pswpout", 0) for x in xs])
            print(
                f"| `{r0['profile']}` | {len(xs)} "
                f"| {med([x['tokens_per_sec'] for x in xs]):.2f} "
                f"| {med([x['effective_gb_s'] for x in xs]):.2f} "
                f"| {med([x['step_p50_ms'] for x in xs]):.1f} / {med([x['step_p99_ms'] for x in xs]):.1f} "
                f"| {med([x['majflt'] for x in xs]):,.0f} "
                f"| {pi:,.0f} / {po:,.0f} "
                f"| {sum(x.get('checksum_errors', 0) for x in xs)} |"
            )
        print()

    # Also dump ublk daemon stats JSONs if present
    stats_files = sorted(glob.glob(os.path.join(args.results_dir, "ublk_stats_*.json")))
    if stats_files:
        print("## `ublk` Daemon Compression Pool Stats\n")
        for sf in stats_files:
            with open(sf) as f:
                st = json.load(f)
            print(
                f"- `{st['mode']}` (Q={st['queues']}, spin={st['spin_us']}µs): "
                f"stored=`{st['stored_pages']:,}` pages, pool=`{st['pool_mb']:.1f} MiB`, "
                f"**pool_ratio = `{st['pool_ratio']:.3f}×`**"
            )
        print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
