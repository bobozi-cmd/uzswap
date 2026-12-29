#!/usr/bin/env python3
"""Unit tests for bench/summarize.py config validation and duplicate-repeat rejection."""

import json
import os
import subprocess
import sys
import tempfile


SUMMARIZE = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "bench", "summarize.py"))


def make_entry(mem_limit="320MiB", repeat=1, ops=262144):
    return {
        "profile": "zswap_lz4",
        "workload": "rand_zipf",
        "pattern": "high",
        "threads": 1,
        "working_set_mb": 512,
        "mem_limit": mem_limit,
        "swap_total": "2048MiB",
        "zswap_max_pool_percent": "20",
        "warmup_ops": 131072,
        "ops": ops,
        "write_ratio": 0.2,
        "zipf_alpha": 0.99,
        "bin_sha256": "abc123",
        "repeat": repeat,
        "elapsed_ms": 300.0,
        "ops_per_sec": 800000.0,
        "checksum_errors": 0,
        "app_op_latency_us": {"p50": 0.2, "p99": 3.5, "p999": 400.0},
        "rusage": {"majflt": 25000},
        "kernel_vmstat_delta": {"zswpin": 40000, "pswpin": 0},
        "zswap_pool_peaks": {"peak_pool_total_size": 70000000, "stored_pages_at_peak_pool": 60000},
        "effective_pool_ratio": 3.51,
        "group_config": {
            "profile": "zswap_lz4",
            "workload": "rand_zipf",
            "pattern": "high",
            "threads": 1,
            "working_set_mb": 512,
            "mem_limit": mem_limit,
            "swap_total": "2048MiB",
            "zswap_max_pool_percent": "20",
            "warmup_ops": 131072,
            "ops": ops,
            "write_ratio": 0.2,
            "zipf_alpha": 0.99,
            "bin_sha256": "abc123",
        },
    }


def run_summarize(tmpdir):
    return subprocess.run(
        [sys.executable, SUMMARIZE, tmpdir],
        capture_output=True,
        text=True,
    )


def main():
    # 1. Mixed mem_limit (256MiB vs 320MiB) must be rejected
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

    # 3. Compatible repeats must succeed
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "a.json"), "w") as f:
            json.dump(make_entry(repeat=1), f)
        with open(os.path.join(d, "b.json"), "w") as f:
            json.dump(make_entry(repeat=2), f)
        res = run_summarize(d)
        assert res.returncode == 0, f"Expected success, got {res.returncode}:\n{res.stderr}"
        assert "3.51×" in res.stdout, res.stdout

    print("test_summarize.py: all checks passed")


if __name__ == "__main__":
    main()
