#!/usr/bin/env python3
"""Summarize N-29 Semantic KV-Cache Quantization (BF16 -> Q8_0 / Q4_0) in ublk."""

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

    by_wl = collections.defaultdict(lambda: collections.defaultdict(list))
    for path in load_files(args.results_dir, args.manifest):
        with open(path) as f:
            d = json.load(f)
        if d.get("exp") == "llm_offload":
            by_wl[d["workload"]][d["case_tag"]].append(d)

    # Load ublk daemon pool stats
    pool_stats = {}
    for sf in sorted(glob.glob(os.path.join(args.results_dir, "ublk_stats_*.json"))):
        with open(sf) as f:
            st = json.load(f)
        pool_stats[f"ublk_{st['mode']}"] = st

    print("# N-29: Semantic KV-Cache Quantization in `ublk` (`BF16 → Q8_0 / Q4_0`) Summary\n")

    order = ["ram_no_swap", "ublk_ram_lz4", "ublk_bf16_zstd", "ublk_kv_q8", "ublk_kv_q4", "ublk_kv_q4_lz4"]
    def sk(tag):
        for i, k in enumerate(order):
            if k in tag:
                return i
        return 99

    for wl in ("kv_attn", "moe_gemv"):
        if wl not in by_wl:
            continue
        print(f"## Workload: `{wl}` (512 MiB BF16 / 320 MiB Cgroup, 4T, 2.3 GHz)\n")
        print("| Profile | N | Tokens/s | BW (GB/s) | Step P50/P99 (ms) | Pool Ratio (Pool MB) | Quantized Pages | Attn Cosine Sim | Rel RMSE | Err |")
        print("| :--- | ---: | ---: | ---: | ---: | :--- | ---: | ---: | ---: | ---: |")
        for tag in sorted(by_wl[wl], key=sk):
            xs = by_wl[wl][tag]
            prof = xs[0]["profile"]
            st = pool_stats.get(prof)
            if st:
                pr = f"**{st['pool_ratio']:.2f}×** ({st['pool_mb']:.0f}M)"
                qp = f"{st.get('quantized_pages', 0):,}"
            else:
                pr = "1.00× (RAM)"
                qp = "-"
            print(
                f"| `{prof}` | {len(xs)} "
                f"| {med([x['tokens_per_sec'] for x in xs]):.2f} "
                f"| {med([x['effective_gb_s'] for x in xs]):.2f} "
                f"| {med([x['step_p50_ms'] for x in xs]):.1f} / {med([x['step_p99_ms'] for x in xs]):.1f} "
                f"| {pr} | {qp} "
                f"| {med([x.get('attn_cosine_sim', 1.0) for x in xs]):.5f} "
                f"| {med([x.get('attn_rel_rmse', 0.0) for x in xs]):.4f} "
                f"| {sum(x.get('checksum_errors', 0) for x in xs)} |"
            )
        print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
