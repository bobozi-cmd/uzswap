#!/usr/bin/env python3
"""
N-30: Real llama.cpp Multi-Session FP16 KV-Cache Offloading Benchmark
Drives a live llama-server (Qwen2.5-0.5B-Instruct, 4 slots x 8K ctx, FP16 KV-Cache)
through:
  1. Prefill 4 distinct ~2,400-token technical contexts (populating real dense FP16 KV-Cache).
  2. Force anonymous KV-Cache eviction via cgroup v2 memory.reclaim (swappiness=200),
     swapping real FP16 KV-Cache pages out to ublk / kernel zswap without evicting mmap weights.
  3. Resume all 4 cold sessions across 3 multi-turn Q&A rounds (12 completions, 384 greedy tokens)
     with cache_prompt=true, measuring real TTFT, decode tok/s, VmSwap, exact token match, and ΔPPL.
"""

import argparse
import json
import math
import os
import statistics
import subprocess
import sys
import time
import urllib.request


SESSIONS = [
    {
        "slot": 0,
        "topic": "Distributed Storage Engine (AtlasKV)",
        "facts": (
            "Project Codename: AtlasKV-9. Primary Coordinator Port: 7419. "
            "Write-Ahead Log segment size: 64 MiB with CRC32C checksums. "
            "Default Raft election timeout: 450 milliseconds. "
            "Lead architect: Dr. Elena Rostova in Zurich."
        ),
        "filler_unit": (
            "AtlasKV partitions keyspaces into 256 virtual shards using consistent hashing "
            "with bounded loads. Each storage node maintains an in-memory memtable backed by "
            "leveled SSTables, performing asynchronous compaction during low-traffic windows "
            "to keep P99 tail read latency predictable under heavy mixed workloads. "
        ),
        "questions": [
            "What is the primary coordinator port and Raft election timeout of AtlasKV-9?",
            "Who is the lead architect of AtlasKV-9 and what is the WAL segment size?",
            "Summarize how AtlasKV partitions its keyspace and maintains low tail latency."
        ],
    },
    {
        "slot": 1,
        "topic": "Linux Memory Management & ublk Subsystem",
        "facts": (
            "System Codename: Borealis-MM. Kernel baseline: Linux 7.0.0-48. "
            "Default swap cluster order: vm.page-cluster=3 (8 pages per batch). "
            "Maximum ublk queue depth: 128 tags per hardware queue across 4 queues. "
            "Maintainer: Kenji Takahashi in Osaka."
        ),
        "filler_unit": (
            "Modern Linux page reclamation uses Multi-Gen LRU (MGLRU) to separate active "
            "working sets from cold anonymous pages. When cgroup memory limits are reached, "
            "kswapd or direct reclaim writes cold anonymous folios to the configured swap "
            "block device via asynchronous bio submissions over io_uring user block drivers. "
        ),
        "questions": [
            "What is the kernel baseline and default vm.page-cluster setting in Borealis-MM?",
            "Who maintains Borealis-MM and what is the maximum ublk queue depth?",
            "Explain how MGLRU interacts with swap block devices under cgroup memory pressure."
        ],
    },
    {
        "slot": 2,
        "topic": "Compiler Optimization & SIMD Vectorization",
        "facts": (
            "Compiler Codename: VectorForge-17. Target ISA: x86-64 AVX2 with FMA3 and F16C. "
            "Strict C++ standard enforced: C++17 with -Wall -Wextra -Wpedantic. "
            "Vector register width: 256 bits (8 single-precision floats per instruction). "
            "Chief engineer: Priya Nair in Bengaluru."
        ),
        "filler_unit": (
            "Auto-vectorization passes analyze inner loop trip counts, pointer aliasing "
            "annotations, and memory alignment before emitting fused multiply-add instructions. "
            "Branchless quantization kernels avoid unpredictable control flow, allowing "
            "out-of-order execution units to sustain near-peak memory bandwidth on CPU cores. "
        ),
        "questions": [
            "What target ISA and C++ standard does VectorForge-17 enforce?",
            "Who is the chief engineer of VectorForge-17 and what is the vector register width?",
            "Why do branchless quantization kernels perform well on modern out-of-order CPUs?"
        ],
    },
    {
        "slot": 3,
        "topic": "LLM Transformer Inference & KV-Cache Tiering",
        "facts": (
            "Engine Codename: HyperDecode-4B. Attention mechanism: Grouped-Query Attention (GQA). "
            "Native KV-Cache precision: IEEE-754 FP16 (2 bytes per element). "
            "Target quantization group size: 32 elements per symmetric scale block. "
            "Research lead: Marcus Lindqvist in Stockholm."
        ),
        "filler_unit": (
            "During autoregressive decoding, each newly generated token must attend to all "
            "previously cached key and value projections across every transformer layer. "
            "As context length and concurrent user sessions grow, KV-Cache memory footprint "
            "dominates serving cost and rapidly becomes the primary memory capacity bottleneck. "
        ),
        "questions": [
            "What attention mechanism and native KV-Cache precision does HyperDecode-4B use?",
            "Who is the research lead of HyperDecode-4B and what is the quantization group size?",
            "Why does KV-Cache become the primary bottleneck in long-context LLM serving?"
        ],
    },
]


def build_context(sess: dict, repeats: int = 38) -> str:
    body = []
    for i in range(repeats):
        body.append(f"[Section {i + 1:02d}] {sess['filler_unit']}")
    return (
        f"<|im_start|>system\nYou are a precise technical assistant. Answer concisely based only on the document.<|im_end|>\n"
        f"<|im_start|>user\nDocument: {sess['topic']}\n"
        f"Key Facts: {sess['facts']}\n\n"
        + "\n".join(body)
        + "\n"
    )


def post_completion(url: str, payload: dict) -> dict:
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        url, data=data, headers={"Content-Type": "application/json"}, method="POST"
    )
    t0 = time.perf_counter()
    with urllib.request.urlopen(req, timeout=300) as resp:
        res = json.loads(resp.read().decode("utf-8"))
    res["_wall_ms"] = (time.perf_counter() - t0) * 1000.0
    return res


def read_proc_mem(pid: int) -> dict:
    out = {}
    try:
        with open(f"/proc/{pid}/status", "r") as f:
            for line in f:
                for k in ("VmRSS", "RssAnon", "RssFile", "VmSwap"):
                    if line.startswith(k + ":"):
                        out[k] = int(line.split()[1])
    except Exception:
        pass
    return out


def trigger_reclaim(cgroup_path: str, mb: int) -> tuple[bool, str]:
    if not cgroup_path:
        return False, "disabled"
    reclaim_file = os.path.join(cgroup_path, "memory.reclaim")
    # Linux 6.8+/7.0 supports swappiness=200 on memory.reclaim to evict ONLY anon KV-Cache!
    for cmd_val in (f"{mb}M swappiness=200", f"{mb}M"):
        p = subprocess.run(
            ["sudo", "tee", reclaim_file],
            input=cmd_val + "\n",
            text=True,
            capture_output=True,
        )
        if p.returncode == 0:
            return True, cmd_val
    return False, "failed"


def evict_block_dev(dev_path: str, server_pid: int) -> tuple[bool, str]:
    """Signal libuzswap_kv_tier.so (SIGUSR1) to msync + MADV_DONTNEED + FADV_DONTNEED ONLY the KV-Cache."""
    p = subprocess.run(["sudo", "kill", "-USR1", str(server_pid)], capture_output=True, text=True)
    if p.returncode != 0:
        return False, p.stderr.strip()
    # Wait briefly for synchronous msync+fadvise to complete and also drop any clean block cache
    time.sleep(0.2)
    code = (
        f"import os; fd=os.open({dev_path!r}, os.O_RDWR); "
        "os.fsync(fd); os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED); os.close(fd)"
    )
    p2 = subprocess.run(["sudo", "python3", "-c", code], capture_output=True, text=True)
    return (p2.returncode == 0), f"SIGUSR1+fadvise({dev_path})"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:18080/completion")
    ap.add_argument("--server-pid", type=int, required=True)
    ap.add_argument("--cgroup-path", default="")
    ap.add_argument("--evict-dev", default="")
    ap.add_argument("--reclaim-mb", type=int, default=512)
    ap.add_argument("--filler-repeats", type=int, default=38)
    ap.add_argument("--n-predict", type=int, default=32)
    ap.add_argument("--profile", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    contexts = [build_context(s, args.filler_repeats) for s in SESSIONS]

    # Phase 1: Prefill all 4 slots to populate real dense FP16 KV-Cache
    prefill_stats = []
    for idx, sess in enumerate(SESSIONS):
        prompt = contexts[idx] + "Acknowledge readiness with 'OK'.<|im_end|>\n<|im_start|>assistant\n"
        res = post_completion(
            args.url,
            {
                "prompt": prompt,
                "n_predict": 2,
                "temperature": 0.0,
                "cache_prompt": True,
                "id_slot": sess["slot"],
            },
        )
        tim = res.get("timings", {})
        prefill_stats.append({
            "slot": sess["slot"],
            "prompt_n": tim.get("prompt_n", 0),
            "prompt_ms": tim.get("prompt_ms", 0.0),
            "wall_ms": res["_wall_ms"],
        })

    mem_after_prefill = read_proc_mem(args.server_pid)

    # Phase 2: 3 multi-turn cold-session rounds (evict KV-Cache before each round!)
    turns = []
    reclaim_logs = []
    for r in range(3):
        if args.evict_dev:
            t_rec = time.perf_counter()
            ok, mode_used = evict_block_dev(args.evict_dev, args.server_pid)
            rec_ms = (time.perf_counter() - t_rec) * 1000.0
            mem_post_rec = read_proc_mem(args.server_pid)
            reclaim_logs.append({
                "round": r,
                "ok": ok,
                "mode": mode_used,
                "reclaim_ms": rec_ms,
                "mem": mem_post_rec,
            })
        elif args.cgroup_path:
            t_rec = time.perf_counter()
            ok, mode_used = trigger_reclaim(args.cgroup_path, args.reclaim_mb)
            rec_ms = (time.perf_counter() - t_rec) * 1000.0
            mem_post_rec = read_proc_mem(args.server_pid)
            reclaim_logs.append({
                "round": r,
                "ok": ok,
                "mode": mode_used,
                "reclaim_ms": rec_ms,
                "mem": mem_post_rec,
            })

        for idx, sess in enumerate(SESSIONS):
            q = sess["questions"][r]
            prompt = contexts[idx] + f"Question: {q}<|im_end|>\n<|im_start|>assistant\n"
            res = post_completion(
                args.url,
                {
                    "prompt": prompt,
                    "n_predict": args.n_predict,
                    "temperature": 0.0,
                    "cache_prompt": True,
                    "id_slot": sess["slot"],
                    "n_probs": 1,
                },
            )
            tim = res.get("timings", {})
            probs = res.get("completion_probabilities") or res.get("probs") or []
            tok_records = [
                {
                    "id": p.get("id"),
                    "token": p.get("token", ""),
                    "logprob": p.get("logprob", 0.0),
                }
                for p in probs
            ]
            turns.append({
                "round": r,
                "slot": sess["slot"],
                "cache_n": tim.get("cache_n", 0),
                "prompt_n": tim.get("prompt_n", 0),
                "prompt_ms": tim.get("prompt_ms", 0.0),
                "predicted_n": tim.get("predicted_n", 0),
                "predicted_ms": tim.get("predicted_ms", 0.0),
                "predicted_tok_s": tim.get("predicted_per_second", 0.0),
                "wall_ms": res["_wall_ms"],
                "content": res.get("content", ""),
                "tokens": tok_records,
            })

    mem_final = read_proc_mem(args.server_pid)

    ttfts = [t["prompt_ms"] for t in turns]
    walls = [t["wall_ms"] for t in turns]
    toks_s = [t["predicted_tok_s"] for t in turns if t["predicted_tok_s"] > 0]
    all_lps = [tk["logprob"] for t in turns for tk in t["tokens"]]
    ppl = math.exp(-statistics.mean(all_lps)) if all_lps else 0.0

    summary = {
        "profile": args.profile,
        "prefill": prefill_stats,
        "mem_after_prefill": mem_after_prefill,
        "reclaim_logs": reclaim_logs,
        "mem_final": mem_final,
        "metrics": {
            "num_turns": len(turns),
            "total_predicted_tokens": sum(t["predicted_n"] for t in turns),
            "mean_cache_n": statistics.mean(t["cache_n"] for t in turns),
            "ttft_p50_ms": statistics.median(ttfts),
            "ttft_mean_ms": statistics.mean(ttfts),
            "wall_p50_ms": statistics.median(walls),
            "total_turns_wall_s": sum(walls) / 1000.0,
            "decode_tok_s_mean": statistics.mean(toks_s) if toks_s else 0.0,
            "mean_logprob": statistics.mean(all_lps) if all_lps else 0.0,
            "perplexity": ppl,
        },
        "turns": turns,
    }
    with open(args.out, "w") as f:
        json.dump(summary, f, indent=2)
    print(json.dumps(summary["metrics"], indent=2))


if __name__ == "__main__":
    main()
