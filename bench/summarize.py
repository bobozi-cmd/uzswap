#!/usr/bin/env python3
"""Summarize repeated uzswap_bench and uzswap_fault_probe JSON outputs into Markdown.

Features:
- Optional `--manifest <file>` scopes input strictly to the exact JSON files generated
  for a run (ignoring unrelated JSONs and stale extra repeats from earlier runs).
- Strictly validates within-profile fixed config & unique repeat IDs.
- Strictly validates cross-backend trajectory parity within each (workload, pattern, threads)
  comparison group: working_set_mb, warmup_ops, ops, write_ratio, zipf_alpha, and per-repeat
  (repeat -> seed) mapping must match across all compared backends.
"""

import argparse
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


def extract_group_config(d: dict, is_probe: bool) -> dict:
    if "group_config" in d and isinstance(d["group_config"], dict):
        return d["group_config"]
    if is_probe:
        return {
            "kind": "fault_probe",
            "profile": d.get("profile"),
            "pattern": d.get("pattern"),
            "working_set_mb": d.get("working_set_mb"),
            "mem_limit": d.get("mem_limit"),
            "swap_total": d.get("swap_total"),
            "zswap_max_pool_percent": d.get("zswap_max_pool_percent"),
            "bin_sha256": d.get("bin_sha256"),
        }
    return {
        "profile": d.get("profile"),
        "workload": d.get("workload"),
        "pattern": d.get("pattern"),
        "threads": d.get("threads"),
        "working_set_mb": d.get("working_set_mb"),
        "mem_limit": d.get("mem_limit"),
        "swap_total": d.get("swap_total"),
        "zswap_max_pool_percent": d.get("zswap_max_pool_percent"),
        "warmup_ops": d.get("warmup_ops"),
        "ops": d.get("ops"),
        "write_ratio": d.get("write_ratio"),
        "zipf_alpha": d.get("zipf_alpha"),
        "bin_sha256": d.get("bin_sha256"),
    }


def validate_group(group_label: str, entries: list, is_probe: bool) -> None:
    """Reject incompatible configs or duplicate repeat numbers within a single profile group."""
    ref_cfg = None
    ref_path = None
    seen_repeats = {}

    for path, d in entries:
        cfg = extract_group_config(d, is_probe)
        if ref_cfg is None:
            ref_cfg = cfg
            ref_path = path
        elif cfg != ref_cfg:
            diff_keys = sorted(k for k in set(ref_cfg) | set(cfg) if ref_cfg.get(k) != cfg.get(k))
            raise ValueError(
                f"Incompatible configs in group {group_label}: "
                f"{os.path.basename(ref_path)} vs {os.path.basename(path)} differ on {diff_keys} "
                f"({ {k: ref_cfg.get(k) for k in diff_keys} } != "
                f"{ {k: cfg.get(k) for k in diff_keys} })"
            )

        rep = d.get("repeat")
        if rep is not None:
            if rep in seen_repeats:
                raise ValueError(
                    f"Duplicate repeat={rep} in group {group_label}: "
                    f"{os.path.basename(seen_repeats[rep])} and {os.path.basename(path)}"
                )
            seen_repeats[rep] = path


def validate_cross_backend_bench(bench_groups: dict) -> None:
    """Ensure all backends in the same (workload, pattern, threads) group share identical
    working_set_mb, warmup_ops, ops, write_ratio, zipf_alpha, and per-repeat seeds."""
    by_comparison = collections.defaultdict(list)
    for (w, pat, t, prof), entries in bench_groups.items():
        by_comparison[(w, pat, t)].append((prof, entries))

    for comp_key, prof_list in by_comparison.items():
        ref_prof = None
        ref_sig = None
        for prof, entries in sorted(prof_list, key=lambda x: x[0]):
            first = entries[0][1]
            rep_seeds = sorted((d.get("repeat"), d.get("seed")) for _, d in entries)
            sig = {
                "working_set_mb": first.get("working_set_mb"),
                "warmup_ops": first.get("warmup_ops"),
                "ops": first.get("ops"),
                "write_ratio": first.get("write_ratio"),
                "zipf_alpha": first.get("zipf_alpha"),
                "repeat_seeds": rep_seeds,
            }
            if ref_sig is None:
                ref_prof = prof
                ref_sig = sig
            elif sig != ref_sig:
                diff_keys = sorted(k for k in ref_sig if ref_sig[k] != sig[k])
                raise ValueError(
                    f"Cross-backend mismatch in {comp_key}: "
                    f"{ref_prof} vs {prof} differ on {diff_keys} "
                    f"({ {k: ref_sig[k] for k in diff_keys} } != "
                    f"{ {k: sig[k] for k in diff_keys} })"
                )


def validate_cross_backend_probe(probe_groups: dict) -> None:
    """Ensure all backends in the same fault_probe pattern group share identical
    working_set_mb, requested_samples, and repeat count."""
    by_pattern = collections.defaultdict(list)
    for (pat, prof), entries in probe_groups.items():
        by_pattern[pat].append((prof, entries))

    for pat, prof_list in by_pattern.items():
        ref_prof = None
        ref_sig = None
        for prof, entries in sorted(prof_list, key=lambda x: x[0]):
            first = entries[0][1]
            gcfg = first.get("group_config", {})
            sig = {
                "working_set_mb": first.get("working_set_mb"),
                "requested_samples": gcfg.get("requested_samples"),
                "repeats": sorted(d.get("repeat") for _, d in entries),
            }
            if ref_sig is None:
                ref_prof = prof
                ref_sig = sig
            elif sig != ref_sig:
                diff_keys = sorted(k for k in ref_sig if ref_sig[k] != sig[k])
                raise ValueError(
                    f"Cross-backend fault_probe mismatch in pattern={pat}: "
                    f"{ref_prof} vs {prof} differ on {diff_keys} "
                    f"({ {k: ref_sig[k] for k in diff_keys} } != "
                    f"{ {k: sig[k] for k in diff_keys} })"
                )


def resolve_input_files(result_dir: str, manifest_path: str | None) -> list[str]:
    if manifest_path:
        files = []
        with open(manifest_path) as f:
            for line in f:
                raw = line.strip()
                if not raw:
                    continue
                p = raw if os.path.isabs(raw) else os.path.join(result_dir, raw)
                if not os.path.isfile(p):
                    raise FileNotFoundError(f"Manifest entry missing: {p}")
                files.append(p)
        return files
    return sorted(glob.glob(os.path.join(result_dir, "*.json")))


def is_benchmark_json(d: dict) -> bool:
    if not isinstance(d, dict):
        return False
    if d.get("kind") == "fault_probe" or ("resident_probe" in d and "fault_in_probe" in d):
        return True
    if "workload" in d and "ops_per_sec" in d:
        return True
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description="Summarize uzswap benchmark JSON results.")
    parser.add_argument("results_dir", help="Directory containing JSON result files.")
    parser.add_argument(
        "--manifest",
        default=None,
        help="Optional newline-separated manifest of JSON files belonging to this run.",
    )
    args = parser.parse_args()

    try:
        paths = resolve_input_files(args.results_dir, args.manifest)
    except FileNotFoundError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    bench_groups = collections.defaultdict(list)
    probe_groups = collections.defaultdict(list)

    for path in paths:
        with open(path) as f:
            d = json.load(f)
        if not is_benchmark_json(d):
            if args.manifest:
                print(f"ERROR: Manifest entry is not a valid benchmark JSON: {path}", file=sys.stderr)
                return 1
            # Ignore unrelated JSON files (e.g. notes.json) when scanning a directory.
            continue
        if d.get("kind") == "fault_probe" or os.path.basename(path).startswith("fault_probe__"):
            key = (d.get("pattern", ""), d.get("profile", ""))
            probe_groups[key].append((path, d))
        else:
            key = (
                d.get("workload", ""),
                d.get("pattern", ""),
                d.get("threads", 1),
                d.get("profile", ""),
            )
            bench_groups[key].append((path, d))

    if not bench_groups and not probe_groups:
        print(f"No benchmark JSON files found in {args.results_dir}", file=sys.stderr)
        return 1

    try:
        for key, entries in bench_groups.items():
            validate_group(str(key), entries, is_probe=False)
        for key, entries in probe_groups.items():
            validate_group(f"fault_probe:{key}", entries, is_probe=True)
        validate_cross_backend_bench(bench_groups)
        validate_cross_backend_probe(probe_groups)
    except ValueError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    print("# Kernel Baseline Benchmark Summary\n")

    if bench_groups:
        sample = next(iter(bench_groups.values()))[0][1]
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
            "MajFlt | zswpin | pswpin | Peak Pool (MiB) | Paired Pool Ratio | Err |"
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
            items = [d for _, d in bench_groups[key]]
            w, pat, t, prof = key
            ops_val = items[0].get("ops", 0)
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
                f"| {len(items)} | {ops_val:,} | {med(elapsed_vals):.1f} "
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
            "> Resident probe re-checks `mincore()` before every access and is only marked valid when `resident_probe.majflt == 0`. "
            "Fault-in timing includes `verify_page()` checksum and any synchronous kernel reclaim under the cgroup limit.\n"
        )
        print(
            "| Pattern | Profile | N | Res Valid | Res Samples | Res MajFlt | Res P50 (µs) | Res P99 (µs) | "
            "Fault Samples | Fault MajFlt | Fault P50 (µs) | Fault P90 (µs) | Fault P99 (µs) | Fault P99.9 (µs) | "
            "zswpin | pswpin | Err |"
        )
        print(
            "| :--- | :--- | ---: | :--- | ---: | ---: | ---: | ---: | "
            "---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
        )
        for key in sorted(probe_groups.keys(), key=lambda k: (k[0], PROFILE_ORDER.get(k[1], 99), k[1])):
            items = [d for _, d in probe_groups[key]]
            pat, prof = key
            res_valid_items = [
                r for r in items
                if r["resident_probe"].get("majflt", 1) == 0 and r["resident_probe"].get("samples", 0) > 0
            ]
            res_samples = [r["resident_probe"]["samples"] for r in items]
            res_majflt = [r["resident_probe"].get("majflt", 0) for r in items]
            if res_valid_items:
                res_p50_str = f"{med([r['resident_probe']['p50_us'] for r in res_valid_items]):.2f}"
                res_p99_str = f"{med([r['resident_probe']['p99_us'] for r in res_valid_items]):.2f}"
            else:
                res_p50_str = "INVALID"
                res_p99_str = "INVALID"

            flt_n = [r["fault_in_probe"]["samples"] for r in items]
            flt_maj = [r["fault_in_probe"].get("majflt", 0) for r in items]
            flt_p50 = [r["fault_in_probe"]["p50_us"] for r in items]
            flt_p90 = [r["fault_in_probe"]["p90_us"] for r in items]
            flt_p99 = [r["fault_in_probe"]["p99_us"] for r in items]
            flt_p999 = [r["fault_in_probe"]["p999_us"] for r in items]
            zswpin = [r.get("kernel_vmstat_delta", {}).get("zswpin", 0) for r in items]
            pswpin = [r.get("kernel_vmstat_delta", {}).get("pswpin", 0) for r in items]
            errs = sum(r.get("checksum_errors", 0) for r in items)

            print(
                f"| {pat} | `{prof}` | {len(items)} | {len(res_valid_items)}/{len(items)} "
                f"| {med(res_samples):,.0f} | {med(res_majflt):,.0f} | {res_p50_str} | {res_p99_str} "
                f"| {med(flt_n):,.0f} | {med(flt_maj):,.0f} | {med(flt_p50):.2f} | {med(flt_p90):.2f} "
                f"| {med(flt_p99):.2f} | {med(flt_p999):.2f} "
                f"| {med(zswpin):,.0f} | {med(pswpin):,.0f} | {errs} |"
            )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
