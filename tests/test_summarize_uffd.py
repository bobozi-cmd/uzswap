#!/usr/bin/env python3
"""Unit tests for bench/summarize_uffd.py and bench/run_uffd_overhead.sh safety."""

import json
import os
import stat
import subprocess
import sys
import tempfile


REPO_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SUMMARIZE = os.path.join(REPO_DIR, "bench", "summarize_uffd.py")
RUNNER = os.path.join(REPO_DIR, "bench", "run_uffd_overhead.sh")


def make_a2_entry(
    case_tag="a2__move__busy_poll_pinned",
    repeat=1,
    samples=4096,
    bin_sha256="deadbeef00000001",
    p50=3.10,
):
    gc = {
        "case_tag": case_tag,
        "bin_sha256": bin_sha256,
        "cli_args": ["--exp", "a2", "--mode", "move", "--wait", "busy_poll_pinned", "--samples", str(samples)],
    }
    return {
        "exp": "a2",
        "mode": "move",
        "wait": "busy_poll_pinned",
        "samples": samples,
        "overlap_t3_before_t2": 100,
        "checksum_errors": 0,
        "t_total_us": {"mean": p50, "p50": p50, "p90": p50 + 0.5, "p99": p50 + 2.0},
        "t_notify_us": {"mean": 1.0, "p50": 1.0, "p99": 2.0},
        "t_resolve_us": {"mean": 1.5, "p50": 1.5, "p99": 2.5},
        "t_resume_us": {"mean": 0.5, "p50": 0.5, "p99": 1.0},
        "case_tag": case_tag,
        "repeat": repeat,
        "seed": 42 + repeat,
        "bin_sha256": bin_sha256,
        "group_config": gc,
        "config_fingerprint": {"group_config": gc, "repeat": repeat, "seed": 42 + repeat},
    }


def run_summarize(results_dir, manifest=None, cwd=None):
    cmd = [sys.executable, SUMMARIZE]
    if manifest is not None:
        cmd += ["--manifest", manifest]
    cmd.append(results_dir)
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)


def main():
    # 1. Relative OUT_DIR (e.g. "out") with bare filenames in manifest.txt must work cleanly
    with tempfile.TemporaryDirectory() as parent:
        rel_dir = "out"
        abs_dir = os.path.join(parent, rel_dir)
        os.makedirs(abs_dir)
        fname = "a2__move__busy_poll_pinned__r1.json"
        with open(os.path.join(abs_dir, fname), "w") as f:
            json.dump(make_a2_entry(repeat=1), f)
        manifest_rel = os.path.join(rel_dir, "manifest.txt")
        with open(os.path.join(parent, manifest_rel), "w") as f:
            f.write(fname + "\n")
        res = run_summarize(rel_dir, manifest=manifest_rel, cwd=parent)
        assert res.returncode == 0, f"Relative OUT_DIR failed:\n{res.stderr}"
        assert "3.10" in res.stdout, res.stdout

    # 2. Mixed sample count within same case_tag must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "r1.json"), "w") as f:
            json.dump(make_a2_entry(repeat=1, samples=1024), f)
        with open(os.path.join(d, "r2.json"), "w") as f:
            json.dump(make_a2_entry(repeat=2, samples=4096), f)
        res = run_summarize(d)
        assert res.returncode != 0, "Expected failure on mixed samples"
        assert "Incompatible configs" in res.stderr, res.stderr

    # 3. Mixed bin_sha256 within same case_tag must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "r1.json"), "w") as f:
            json.dump(make_a2_entry(repeat=1, bin_sha256="aaa111"), f)
        with open(os.path.join(d, "r2.json"), "w") as f:
            json.dump(make_a2_entry(repeat=2, bin_sha256="bbb222"), f)
        res = run_summarize(d)
        assert res.returncode != 0, "Expected failure on mixed bin_sha256"
        assert "Incompatible" in res.stderr, res.stderr

    # 4. Duplicate repeat IDs must be rejected
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "r1a.json"), "w") as f:
            json.dump(make_a2_entry(repeat=1), f)
        with open(os.path.join(d, "r1b.json"), "w") as f:
            json.dump(make_a2_entry(repeat=1), f)
        res = run_summarize(d)
        assert res.returncode != 0, "Expected failure on duplicate repeat"
        assert "Duplicate repeat=1" in res.stderr, res.stderr

    # 5. Shrunk repeats via --manifest excludes stale repeats & ignores unrelated notes.json
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "notes.json"), "w") as f:
            json.dump({"note": "unrelated"}, f)
        for rep, val in [(1, 3.10), (2, 3.10), (3, 99.99)]:
            with open(os.path.join(d, f"a2__move__busy_poll_pinned__r{rep}.json"), "w") as f:
                json.dump(make_a2_entry(repeat=rep, p50=val), f)
        manifest = os.path.join(d, "manifest.txt")
        with open(manifest, "w") as f:
            f.write("a2__move__busy_poll_pinned__r1.json\n")
            f.write("a2__move__busy_poll_pinned__r2.json\n")
        res = run_summarize(d, manifest=manifest)
        assert res.returncode == 0, f"Manifest scope failed:\n{res.stderr}"
        assert "3.10 (3.10–3.10)" in res.stdout, res.stdout
        assert "99.99" not in res.stdout, res.stdout

    # 6. Fresh run_uffd_overhead.sh refuses non-empty OUT_DIR and preserves notes.json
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
        assert os.path.isfile(notes_path), "notes.json must be preserved"

    # 7. End-to-end mock probe test: relative OUT_DIR=out, RESUME=1 skips matching
    #    fingerprint and re-runs when binary content (bin_sha256) or A2_SAMPLES changes.
    with tempfile.TemporaryDirectory() as work:
        mock_probe = os.path.join(work, "mock_probe.py")
        probe_v1 = """#!/usr/bin/env python3
import json, sys
args = sys.argv[1:]
kv = {args[i]: args[i+1] for i in range(0, len(args), 2)}
exp = kv["--exp"]
if exp == "a1":
    out = {"exp":"a1","working_set_mb":512,"num_pages":1,
           "registration_us":{"single_512m_register":1.0,"single_512m_unregister":1.0,"multi_128x4m_register":1.0,"multi_128x4m_unregister":1.0,"populated_512m_wp_register":10.0,"populated_512m_writeprotect":5000.0},
           "hot_path":[{"variant":v,"read_ops_s":1.0,"read_p50_us":1.0,"read_p99_us":1.0,"first_write_ops_s":1.0,"first_write_p50_us":1.0,"first_write_p99_us":1.0,"steady_write_ops_s":1.0,"steady_write_p50_us":1.0,"steady_write_p99_us":1.0,"majflt":0,"checksum_errors":0} for v in ("mmap_plain","uffd_missing","uffd_wp_async")]}
elif exp == "a2":
    out = {"exp":"a2","mode":kv["--mode"],"wait":kv.get("--wait","sigbus_inline"),"fault_gap_us":int(kv.get("--fault-gap-us","0")),"samples":int(kv["--samples"]),"overlap_t3_before_t2":0,"handler_cpu_ms":1.0,"handler_polls":0,"checksum_errors":0,
           "t_total_us":{"mean":1.0,"p50":1.0,"p90":1.0,"p99":1.0},"t_with_verify_us":{"p50":1.2,"p99":1.5},"t_notify_us":{"mean":1.0,"p50":1.0,"p99":1.0},"t_resolve_us":{"mean":1.0,"p50":1.0,"p99":1.0},"t_resume_us":{"mean":1.0,"p50":1.0,"p99":1.0}}
elif exp == "a3":
    out = {"exp":"a3","mode":kv["--mode"],"wait":kv["--wait"],"a3_total_mb":int(kv["--a3-total-mb"]),"chunk_pages":int(kv["--chunk-pages"]),"chunk_kb":4,"with_lz4":kv["--with-lz4"]=="1","chunk_lz4_ratio":5.9,"num_chunks":1,"elapsed_ms":1.0,"end_to_end_bw_mb_s":1000.0,"first_byte_p50_us":3.0,"first_byte_p99_us":4.0,"first_byte_mean_us":3.0,"per_page_full_util_p50_us":3.0,"per_page_full_util_mean_us":3.0,"handler_decomp_p50_us":0.5,"handler_ioctl_p50_us":1.5,"handler_minflt":0,"handler_cpu_ms":1.0,"checksum_errors":0}
elif exp == "a4":
    out = {"exp":"a4","threads":int(kv["--threads"]),"batch_pages":int(kv["--batch-pages"]),"noise_mode":kv.get("--noise-mode","active"),"madvise":{"evict_pages":1,"total_us":1000.0,"per_page_us":1.0,"batch_p50_us":1.0,"batch_p99_us":1.0,"tlb_shootdowns":100},"dirty_tracking":{"working_set_mb":512,"dirty_pct":int(kv["--dirty-pct"]),"expected_dirty":10,"read_hot_pages":5,"cold_pages":5,"written_pages_found":10,"exact_set_match":True,"rescan_dirty_found":0,"scan_ms":1.0,"us_per_1k_pages":1.0},"wp_interaction":{"plain_copy_dirty":1,"mode_wp_copy_before_write":0,"mode_wp_copy_after_write":1,"move_before_write":1}}
else:
    out = {"exp":"a5","topology":kv["--topology"],"mode":kv["--mode"],"wait":kv.get("--wait","sigbus_inline"),"access_pattern":kv.get("--access-pattern","disjoint"),"threads":int(kv["--threads"]),"total_threads":int(kv["--threads"])+1,"total_faults":1,"elapsed_ms":1.0,"faults_per_sec":1000.0,"faults_per_cpu_s":500.0,"user_ms":1.0,"sys_ms":1.0,"nvcsw":1,"nivcsw":0,"eexist_count":0,"p50_us":1.0,"p99_us":1.0,"p999_us":1.0,"checksum_errors":0}
print(json.dumps(out))
"""
        with open(mock_probe, "w") as f:
            f.write(probe_v1)
        os.chmod(mock_probe, os.stat(mock_probe).st_mode | stat.S_IEXEC)

        env = os.environ.copy()
        env["PROBE_BIN"] = mock_probe
        env["OUT_DIR"] = "out"  # relative OUT_DIR!
        env["REPEATS"] = "1"
        env["A2_SAMPLES"] = "128"
        res1 = subprocess.run(["bash", RUNNER], cwd=work, env=env, capture_output=True, text=True)
        assert res1.returncode == 0, f"Mock run 1 failed:\n{res1.stderr}\n{res1.stdout}"
        manifest_path = os.path.join(work, "out", "manifest.txt")
        with open(manifest_path) as f:
            first_line = f.readline().strip()
        assert "/" not in first_line, f"Manifest must store bare filenames, got: {first_line}"

        # Resume with identical config must skip all
        env["RESUME"] = "1"
        res2 = subprocess.run(["bash", RUNNER], cwd=work, env=env, capture_output=True, text=True)
        assert res2.returncode == 0, f"Mock resume failed:\n{res2.stderr}"
        assert "[skip]" in res2.stdout and "[run]" not in res2.stdout, res2.stdout

        # Resume with changed A2_SAMPLES must rerun a2 cases
        env["A2_SAMPLES"] = "256"
        res3 = subprocess.run(["bash", RUNNER], cwd=work, env=env, capture_output=True, text=True)
        assert res3.returncode == 0, f"Mock param-change resume failed:\n{res3.stderr}"
        assert "[rerun] a2__move__busy_poll_pinned__r1" in res3.stdout, res3.stdout

        # Resume after modifying binary (changing bin_sha256) must rerun everything
        with open(mock_probe, "a") as f:
            f.write("\n# binary changed\n")
        res4 = subprocess.run(["bash", RUNNER], cwd=work, env=env, capture_output=True, text=True)
        assert res4.returncode == 0, f"Mock bin-change resume failed:\n{res4.stderr}"
        assert "[skip]" not in res4.stdout and "[rerun]" in res4.stdout, res4.stdout

    print("test_summarize_uffd.py: all 7 checks passed")


if __name__ == "__main__":
    main()
