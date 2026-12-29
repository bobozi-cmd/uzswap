#!/usr/bin/env python3
"""Summarize Direction A (userfaultfd) overhead anatomy JSON outputs (Exp A1-A5).

Validates group_config consistency and repeat uniqueness within every case_tag
group, and supports exact-scoped aggregation via --manifest with bare filenames.
"""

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


def validate_group(exp: str, tag: str, items: list[dict]) -> None:
    seen_repeats = set()
    ref_gc = items[0].get("group_config")
    ref_sha = items[0].get("bin_sha256")
    for idx, d in enumerate(items):
        rep = d.get("repeat")
        if rep is not None:
            if rep in seen_repeats:
                raise ValueError(f"Duplicate repeat={rep} in {exp}/{tag}")
            seen_repeats.add(rep)
        gc = d.get("group_config")
        if gc != ref_gc:
            raise ValueError(
                f"Incompatible configs in {exp}/{tag} (item {idx}):\n"
                f"  expected: {ref_gc}\n  actual:   {gc}"
            )
        if d.get("bin_sha256") != ref_sha:
            raise ValueError(
                f"Incompatible bin_sha256 in {exp}/{tag}: {ref_sha} vs {d.get('bin_sha256')}"
            )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("results_dir")
    parser.add_argument("--manifest", default=None)
    args = parser.parse_args()

    by_exp = collections.defaultdict(lambda: collections.defaultdict(list))
    try:
        paths = load_files(args.results_dir, args.manifest)
    except FileNotFoundError as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1

    env_info = None
    for path in paths:
        with open(path) as f:
            d = json.load(f)
        if not isinstance(d, dict):
            continue
        exp = d.get("exp")
        if exp not in ("a1", "a2", "a3", "a4", "a5"):
            continue
        if env_info is None and isinstance(d.get("group_config"), dict):
            env_info = d["group_config"].get("env")
        by_exp[exp][d.get("case_tag", os.path.basename(path))].append(d)

    for exp, groups in by_exp.items():
        for tag, items in groups.items():
            try:
                validate_group(exp, tag, items)
            except ValueError as e:
                print(f"Validation error: {e}", file=sys.stderr)
                return 1

    print("# Direction A (userfaultfd) Overhead Anatomy Summary\n")
    if env_info:
        print(
            f"> Env: kernel=`{env_info.get('kernel')}` · governor=`{env_info.get('governor')}` · "
            f"no_turbo=`{env_info.get('no_turbo')}` · THP=`{env_info.get('thp')}` · "
            f"page-cluster=`{env_info.get('page_cluster')}`\n"
        )

    # Exp A1
    if "a1" in by_exp:
        items = [r for grp in by_exp["a1"].values() for r in grp]
        print(f"## Exp A1: Registration, WP Arming, & Resident Hot-Path Tax (N={len(items)})\n")
        print(
            f"- `UFFDIO_REGISTER` (1×512 MiB empty): **{med([r['registration_us']['single_512m_register'] for r in items]):.1f} µs** · "
            f"`UNREGISTER`: **{med([r['registration_us']['single_512m_unregister'] for r in items]):.1f} µs**"
        )
        print(
            f"- `UFFDIO_REGISTER` (128×4 MiB empty): **{med([r['registration_us']['multi_128x4m_register'] for r in items]):.1f} µs** · "
            f"`UNREGISTER`: **{med([r['registration_us']['multi_128x4m_unregister'] for r in items]):.1f} µs**"
        )
        if "populated_512m_writeprotect" in items[0]["registration_us"]:
            print(
                f"- Populated 512 MiB `MODE_WP REGISTER`: **{med([r['registration_us']['populated_512m_wp_register'] for r in items]):.1f} µs** · "
                f"`UFFDIO_WRITEPROTECT`: **{med([r['registration_us']['populated_512m_writeprotect'] for r in items])/1000.0:.2f} ms**\n"
            )
        else:
            print()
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
        base_tags = [t for t in sorted(by_exp["a2"].keys()) if not t.startswith("a2gap__")]
        gap_tags = [t for t in sorted(by_exp["a2"].keys()) if t.startswith("a2gap__")]
        if base_tags:
            print("## Exp A2: Single-Page Fault 4-Stage Breakdown (Median across Repeats)\n")
            print("| Mode | Wait Policy | N | Total P50 (µs) (Min–Max) | With-Verify P50 (µs) | Total P99 (µs) | T_notify P50 | T_resolve P50 | T_resume P50 | Overlap | H-CPU (ms) | Err |")
            print("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
            for tag in base_tags:
                items = by_exp["a2"][tag]
                r0 = items[0]
                wv = med([x.get("t_with_verify_us", {}).get("p50", 0.0) for x in items])
                print(
                    f"| `{r0['mode']}` | `{r0['wait']}` | {len(items)} "
                    f"| {fmt_range([x['t_total_us']['p50'] for x in items])} "
                    f"| {wv:.2f} "
                    f"| {med([x['t_total_us']['p99'] for x in items]):.2f} "
                    f"| {med([x['t_notify_us']['p50'] for x in items]):.2f} "
                    f"| {med([x['t_resolve_us']['p50'] for x in items]):.2f} "
                    f"| {med([x['t_resume_us']['p50'] for x in items]):.2f} "
                    f"| {med([x.get('overlap_t3_before_t2', 0) for x in items]):.0f}/{r0['samples']} "
                    f"| {med([x.get('handler_cpu_ms', 0.0) for x in items]):.1f} "
                    f"| {sum(x['checksum_errors'] for x in items)} |"
                )
            print()
        if gap_tags:
            print("### Exp A2 Gap Sweep: `hybrid_spin` vs `blocking_poll` Inter-Fault Gap (`copy`)\n")
            print("| Gap (µs) | Wait Policy | N | Total P50 (µs) | T_notify P50 (µs) | Handler CPU (ms) | Handler Polls | Err |")
            print("| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
            rows = []
            for tag in gap_tags:
                items = by_exp["a2"][tag]
                r0 = items[0]
                rows.append((r0.get("fault_gap_us", 0), r0["wait"], items))
            for gap, wait, items in sorted(rows):
                print(
                    f"| {gap} | `{wait}` | {len(items)} "
                    f"| {med([x['t_total_us']['p50'] for x in items]):.2f} "
                    f"| {med([x['t_notify_us']['p50'] for x in items]):.2f} "
                    f"| {med([x.get('handler_cpu_ms', 0.0) for x in items]):.1f} "
                    f"| {med([x.get('handler_polls', 0) for x in items]):.0f} "
                    f"| {sum(x['checksum_errors'] for x in items)} |"
                )
            print()

    # Exp A3
    if "a3" in by_exp:
        print("## Exp A3: Fixed-Working-Set Multi-Page Chunk Recovery & LZ4 Analysis (busy_poll_pinned)\n")
        print("| Mode | LZ4 | Chunk | N | LZ4 Ratio | First-Byte P50/P99 (µs) | Amortized Full-Chunk P50 (µs) | End-to-End BW (MB/s) | Handler Decomp P50 (µs) | Handler Ioctl P50 (µs) | Handler MinFlt | Err |")
        print("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        a3_rows = []
        for tag, items in by_exp["a3"].items():
            r0 = items[0]
            a3_rows.append((r0["mode"], r0["with_lz4"], r0["chunk_pages"], items))
        for mode, lz4, cp, items in sorted(a3_rows):
            ratio_s = f"{med([x['chunk_lz4_ratio'] for x in items]):.3f}×" if lz4 else "-"
            decomp_s = f"{med([x['handler_decomp_p50_us'] for x in items]):.2f}" if lz4 else "-"
            print(
                f"| `{mode}` | {'yes' if lz4 else 'no'} | {cp} ({cp*4}KB) | {len(items)} | {ratio_s} "
                f"| {med([x['first_byte_p50_us'] for x in items]):.2f} / {med([x['first_byte_p99_us'] for x in items]):.2f} "
                f"| {med([x['per_page_full_util_p50_us'] for x in items]):.2f} "
                f"| {med([x['end_to_end_bw_mb_s'] for x in items]):,.1f} "
                f"| {decomp_s} "
                f"| {med([x['handler_ioctl_p50_us'] for x in items]):.2f} "
                f"| {med([x['handler_minflt'] for x in items]):,.0f} "
                f"| {sum(x['checksum_errors'] for x in items)} |"
            )
        print()

    # Exp A4
    if "a4" in by_exp:
        print("## Exp A4: Race-Free madvise(MADV_DONTNEED), TLB Shootdowns, & Dirty-Page Scan\n")
        print("### Part 1: `madvise(MADV_DONTNEED)` Batch Size × Threads × Noise Mode\n")
        print("| Threads | Noise | Batch Pages | N | Total (ms / 64MiB) | Per-Page (µs) | Batch P50/P99 (µs) | TLB Shootdowns |")
        print("| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |")
        madv_rows = []
        scan_by_dirty = collections.defaultdict(list)
        wp_inter = None
        for tag, items in by_exp["a4"].items():
            r0 = items[0]
            dt = r0["dirty_tracking"]
            if wp_inter is None and "wp_interaction" in r0:
                wp_inter = r0["wp_interaction"]
            if dt["dirty_pct"] == 50:
                madv_rows.append((r0["threads"], r0.get("noise_mode", "active"), r0["batch_pages"], items))
            if r0["threads"] == 1 and r0["batch_pages"] == 64 and r0.get("noise_mode", "active") == "active":
                scan_by_dirty[dt["dirty_pct"]].extend(items)
        for t, nm, bp, items in sorted(madv_rows):
            print(
                f"| {t} | `{nm}` | {bp} ({bp*4}KB) | {len(items)} "
                f"| {med([x['madvise']['total_us']/1000.0 for x in items]):.2f} "
                f"| {med([x['madvise']['per_page_us'] for x in items]):.3f} "
                f"| {med([x['madvise']['batch_p50_us'] for x in items]):.2f} / {med([x['madvise']['batch_p99_us'] for x in items]):.2f} "
                f"| {med([x['madvise'].get('tlb_shootdowns', 0) for x in items]):,.0f} |"
            )
        print("\n### Part 2: `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN` Dirty-Page Tracking (512 MiB)\n")
        print("| Dirty % | N | Expected Dirty | Found Dirty | Read-Hot / Cold | Exact Set Match | Rescan Dirty | Scan Time (ms) | µs / 1K pages |")
        print("| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for dp in sorted(scan_by_dirty.keys()):
            items = scan_by_dirty[dp]
            r0 = items[0]["dirty_tracking"]
            exact_ok = sum(1 for x in items if x["dirty_tracking"]["exact_set_match"])
            rescan_sum = sum(x["dirty_tracking"]["rescan_dirty_found"] for x in items)
            print(
                f"| {dp}% | {len(items)} "
                f"| {r0['expected_dirty']:,} "
                f"| {med([x['dirty_tracking']['written_pages_found'] for x in items]):,.0f} "
                f"| {r0['read_hot_pages']:,} / {r0['cold_pages']:,} "
                f"| {exact_ok}/{len(items)} "
                f"| {rescan_sum} "
                f"| {med([x['dirty_tracking']['scan_ms'] for x in items]):.2f} "
                f"| {med([x['dirty_tracking']['us_per_1k_pages'] for x in items]):.2f} |"
            )
        if wp_inter:
            print(
                f"\n- **MISSING + WP_ASYNC Interaction**: plain `UFFDIO_COPY` dirty=`{wp_inter['plain_copy_dirty']}` · "
                f"`UFFDIO_COPY_MODE_WP` before_write=`{wp_inter['mode_wp_copy_before_write']}` → after_write=`{wp_inter['mode_wp_copy_after_write']}` · "
                f"`UFFDIO_MOVE` before_write=`{wp_inter['move_before_write']}`"
            )
        print()

    # Exp A5
    if "a5" in by_exp:
        print("## Exp A5: Multi-Threaded Concurrent Fault Scaling\n")
        print("| Topology | Mode | Wait | Pattern | Fault T | Total T | N | Faults/s Median (Min–Max) | Faults/CPU-s | CPU U/S (ms) | Vol/Invol CSW | EEXIST | P50/P99 (µs) | Err |")
        print("| :--- | :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        a5_rows = []
        for tag, items in by_exp["a5"].items():
            r0 = items[0]
            a5_rows.append((
                r0.get("access_pattern", "disjoint"),
                r0["topology"],
                r0["mode"],
                r0.get("wait", "blocking_poll"),
                r0["threads"],
                items,
            ))
        for pat, topo, mode, wait, t, items in sorted(a5_rows):
            print(
                f"| `{topo}` | `{mode}` | `{wait}` | `{pat}` | {t} | {items[0]['total_threads']} | {len(items)} "
                f"| {fmt_range([x['faults_per_sec'] for x in items], '{:,.0f}')} "
                f"| {med([x['faults_per_cpu_s'] for x in items]):,.0f} "
                f"| {med([x['user_ms'] for x in items]):.1f}/{med([x['sys_ms'] for x in items]):.1f} "
                f"| {med([x['nvcsw'] for x in items]):,.0f}/{med([x['nivcsw'] for x in items]):,.0f} "
                f"| {med([x.get('eexist_count', 0) for x in items]):,.0f} "
                f"| {med([x['p50_us'] for x in items]):.2f} / {med([x['p99_us'] for x in items]):.2f} "
                f"| {sum(x['checksum_errors'] for x in items)} |"
            )
        print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
