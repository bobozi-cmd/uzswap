#!/usr/bin/env python3
"""Unit tests for bench/summarize.py and bench/run_kernel_baseline.sh output-dir safety."""

import json
import os
import subprocess
import sys
import tempfile


REPO_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SUMMARIZE = os.path.join(REPO_DIR, "bench", "summarize.py")
RUNNER = os.path.join(REPO_DIR, "bench", "run_kernel_baseline.sh")


def make_entry(
    profile="zswap_lz4",
    mem_limit="320MiB",
    repeat=1,
    seed=None,
    ops=262144,
    warmup_ops=131072,
    ops_per_sec=800000.0,
):
    if seed is None:
        seed = 42 + repeat
    return {
        "profile": profile,
        "workload": "rand_zipf",
        "pattern": "high",
        "threads": 1,
        "working_set_mb": 512,
        "mem_limit": mem_limit,
        "swap_total": "2048MiB",
        "zswap_max_pool_percent": "20",
        "warmup_ops": warmup_ops,
        "ops": ops,
        "write_ratio": 0.2,
        "zipf_alpha": 0.99,
        "seed": seed,
        "bin_sha256": "abc123",
        "repeat": repeat,
        "elapsed_ms": 300.0,
        "ops_per_sec": ops_per_sec,
        "checksum_errors": 0,
        "app_op_latency_us": {"p50": 0.2, "p99": 3.5, "p999": 400.0},
        "rusage": {"majflt": 25000},
        "kernel_vmstat_delta": {"zswpin": 40000, "pswpin": 0},
        "zswap_pool_peaks": {"peak_pool_total_size": 70000000, "stored_pages_at_peak_pool": 60000},
        "effective_pool_ratio": 3.51,
        "group_config": {
            "profile": profile,
            "workload": "rand_zipf",
            "pattern": "high",
            "threads": 1,
            "working_set_mb": 512,
            "mem_limit": mem_limit,
            "swap_total": "2048MiB",
            "zswap_max_pool_percent": "20",
            "warmup_ops": warmup_ops,
            "ops": ops,
            "write_ratio": 0.2,
            "zipf_alpha": 0.99,
            "bin_sha256": "abc123",
        },
    }


def run_summarize(tmpdir, manifest=None):
    cmd = [sys.executable, SUMMARIZE]
    if manifest is not None:
        cmd += ["--manifest", manifest]
    cmd.append(tmpdir)
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    # 1. Mixed mem_limit (256MiB vs 320MiB) within same profile must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "a.json"), "w") as f:
            json.dump(make_entry(mem_limit="256MiB", repeat=1), f)
        with open(os.path.join(d, "b.json"), "w") as f:
            json.dump(make_entry(mem_limit="320MiB", repeat=2), f)
        res = run_summarize(d)
        assert res.returncode != 0, f"Expected failure on mixed mem_limit, got 0:\n{res.stdout}"
        assert "Incompatible configs" in res.stderr, res.stderr

    # 2. Duplicate repeat IDs must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "a.json"), "w") as f:
            json.dump(make_entry(repeat=1), f)
        with open(os.path.join(d, "b.json"), "w") as f:
            json.dump(make_entry(repeat=1), f)
        res = run_summarize(d)
        assert res.returncode != 0, f"Expected failure on duplicate repeat, got 0:\n{res.stdout}"
        assert "Duplicate repeat=1" in res.stderr, res.stderr

    # 3. Unrelated file preservation: fresh runner refuses non-empty OUT_DIR and keeps notes.json
    with tempfile.TemporaryDirectory() as d:
        notes_path = os.path.join(d, "notes.json")
        with open(notes_path, "w") as f:
            json.dump({"note": "keep me"}, f)
        env = os.environ.copy()
        env["OUT_DIR"] = d
        env.pop("RESUME", None)
        res = subprocess.run(["bash", RUNNER], env=env, capture_output=True, text=True)
        assert res.returncode != 0, "Fresh run must fail on non-empty OUT_DIR"
        assert "not empty" in res.stderr, res.stderr
        assert os.path.isfile(notes_path), "notes.json must not be deleted!"

    # 4. Shrunk repeats (RESUME=1 REPEATS=2 over a 5-repeat dir) scoped via --manifest
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "notes.json"), "w") as f:
            json.dump({"note": "unrelated"}, f)
        for rep, val in [(1, 100.0), (2, 100.0), (3, 900.0), (4, 900.0), (5, 900.0)]:
            with open(os.path.join(d, f"zswap_lz4__rand_zipf__high__t1__r{rep}.json"), "w") as f:
                json.dump(make_entry(repeat=rep, ops_per_sec=val), f)
        manifest = os.path.join(d, "manifest.txt")
        with open(manifest, "w") as f:
            f.write("zswap_lz4__rand_zipf__high__t1__r1.json\n")
            f.write("zswap_lz4__rand_zipf__high__t1__r2.json\n")
        res = run_summarize(d, manifest=manifest)
        assert res.returncode == 0, f"Expected success with manifest, got {res.returncode}:\n{res.stderr}"
        assert "| 2 |" in res.stdout, res.stdout
        assert "100 (100–100)" in res.stdout, res.stdout
        assert "900" not in res.stdout, res.stdout

    # 5. Cross-backend parameter mismatch (LZ4 ops=5000 vs LZO ops=262144) must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "lz4_r1.json"), "w") as f:
            json.dump(make_entry(profile="zswap_lz4", repeat=1, ops=5000), f)
        with open(os.path.join(d, "lzo_r1.json"), "w") as f:
            json.dump(make_entry(profile="zswap_lzo", repeat=1, ops=262144), f)
        res = run_summarize(d)
        assert res.returncode != 0, f"Expected cross-backend ops mismatch failure:\n{res.stdout}"
        assert "Cross-backend mismatch" in res.stderr and "ops" in res.stderr, res.stderr

    # 6. Cross-backend seed mismatch on same repeat must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "lz4_r1.json"), "w") as f:
            json.dump(make_entry(profile="zswap_lz4", repeat=1, seed=43), f)
        with open(os.path.join(d, "lzo_r1.json"), "w") as f:
            json.dump(make_entry(profile="zswap_lzo", repeat=1, seed=99), f)
        res = run_summarize(d)
        assert res.returncode != 0, f"Expected cross-backend seed mismatch failure:\n{res.stdout}"
        assert "Cross-backend mismatch" in res.stderr and "repeat_seeds" in res.stderr, res.stderr

    # 7. Compatible cross-backend repeats + unrelated notes.json in dir mode must succeed
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "notes.json"), "w") as f:
            json.dump({"note": "unrelated"}, f)
        for prof in ("zswap_lz4", "zswap_lzo"):
            for rep in (1, 2):
                with open(os.path.join(d, f"{prof}_r{rep}.json"), "w") as f:
                    json.dump(make_entry(profile=prof, repeat=rep), f)
        res = run_summarize(d)
        assert res.returncode == 0, f"Expected success, got {res.returncode}:\n{res.stderr}"
        assert "3.51×" in res.stdout, res.stdout

    print("test_summarize.py: all 7 checks passed")


if __name__ == "__main__":
    main()
