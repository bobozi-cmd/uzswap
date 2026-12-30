#!/usr/bin/env python3
import json
import math
import os
import statistics
import sys


PROFILES = [
    "ram_no_swap",
    "kernel_zswap_lz4",
    "ublk_ram_lz4",
    "ublk_fp16_zstd",
    "ublk_kv_f16_q8",
    "ublk_kv_f16_q4",
]


def load_json(path: str):
    if not os.path.exists(path):
        return None
    with open(path) as f:
        return json.load(f)


def compare_to_ref(ref_turns: list, cur_turns: list) -> tuple[float, float, int]:
    total = 0
    matched = 0
    dlps = []
    exact_turns = 0
    for rt, ct in zip(ref_turns, cur_turns):
        if rt.get("content", "") == ct.get("content", ""):
            exact_turns += 1
        rtoks = rt.get("tokens", [])
        ctoks = ct.get("tokens", [])
        n = min(len(rtoks), len(ctoks))
        for i in range(n):
            total += 1
            if rtoks[i].get("id") == ctoks[i].get("id"):
                matched += 1
                dlps.append(abs(rtoks[i].get("logprob", 0.0) - ctoks[i].get("logprob", 0.0)))
    match_pct = (100.0 * matched / total) if total > 0 else 0.0
    mean_dlp = statistics.mean(dlps) if dlps else 0.0
    return match_pct, mean_dlp, exact_turns


def main() -> None:
    if len(sys.argv) < 2:
        sys.exit("Usage: summarize_llama_app.py <results_dir>")
    out_dir = sys.argv[1]

    ref = load_json(os.path.join(out_dir, "llama_ram_no_swap.json"))
    ref_turns = ref["turns"] if ref else []
    ref_ppl = ref["metrics"]["perplexity"] if ref else 1.0

    print("# N-30: Real `llama.cpp` (Qwen2.5-0.5B-Instruct) Multi-Session FP16 KV-Cache Offloading Summary\n")
    print("| Profile | TTFT P50 (ms) | Decode (tok/s) | 12-Turn Wall (s) | Reclaim (ms) | Peak VmSwap (MiB) | Nonzero Ratio (Pool MB) | Quantized Pages | Token Match | Exact Turns | Mean \\|Δlogp\\| | PPL (Δ%) |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: | :--- | ---: | ---: | ---: | ---: | ---: |")

    for prof in PROFILES:
        d = load_json(os.path.join(out_dir, f"llama_{prof}.json"))
        if not d:
            continue
        m = d["metrics"]
        recs = d.get("reclaim_logs", [])
        rec_ms = statistics.mean(r["reclaim_ms"] for r in recs) if recs else 0.0
        peak_swap_mb = max((r.get("mem", {}).get("VmSwap", 0) for r in recs), default=0) / 1024.0

        pool_str = "1.00× (RAM)"
        qpages_str = "-"
        if prof.startswith("ublk_"):
            mode = prof[len("ublk_"):]
            st = load_json(os.path.join(out_dir, f"ublk_stats_{mode}.json"))
            if st:
                nzr = st.get("nonzero_ratio", st.get("pool_ratio", 0.0))
                pool_str = f"**{nzr:.2f}×** ({st.get('pool_mb', 0.0):.1f}M)"
                qpages_str = f"{int(st.get('quantized_pages', 0)):,}"
        elif prof == "kernel_zswap_lz4":
            pool_str = "zswap+HDD"

        if ref_turns:
            tok_match, mean_dlp, exact_turns = compare_to_ref(ref_turns, d["turns"])
        else:
            tok_match, mean_dlp, exact_turns = 100.0, 0.0, len(d["turns"])

        ppl = m.get("perplexity", 0.0)
        dppl_pct = ((ppl - ref_ppl) / ref_ppl * 100.0) if ref_ppl > 0 else 0.0

        print(
            f"| `{prof}` | {m['ttft_p50_ms']:.1f} | {m['decode_tok_s_mean']:.2f} | "
            f"{m['total_turns_wall_s']:.2f} | {rec_ms:.0f} | {peak_swap_mb:.1f} | "
            f"{pool_str} | {qpages_str} | {tok_match:.1f}% | {exact_turns}/{m['num_turns']} | "
            f"{mean_dlp:.4f} | {ppl:.3f} ({dppl_pct:+.2f}%) |"
        )

    # Print sample factual answer comparison for Slot 0 Turn 0
    print("\n## Sample Factual Recall (Slot 0 Turn 0: AtlasKV-9 Port & Raft Timeout)\n")
    for prof in PROFILES:
        d = load_json(os.path.join(out_dir, f"llama_{prof}.json"))
        if not d or not d.get("turns"):
            continue
        ans = d["turns"][0]["content"].strip().replace("\n", " ")
        print(f"- **`{prof}`**: `{ans}`")


if __name__ == "__main__":
    main()
