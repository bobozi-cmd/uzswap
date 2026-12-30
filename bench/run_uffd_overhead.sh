#!/usr/bin/env bash
set -euo pipefail

# Runs all 5 Direction A (userfaultfd) overhead anatomy experiments (Exp A1-A5)
# inside pokey-uzswap-run. Protects non-empty OUT_DIR, writes bare filenames to
# manifest.txt, and records full config_fingerprint including host/kernel env.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROBE_BIN="${PROBE_BIN:-${REPO_DIR}/build/uzswap_uffd_probe}"

REPEATS="${REPEATS:-5}"
A2_SAMPLES="${A2_SAMPLES:-4096}"
A2_GAP_SAMPLES="${A2_GAP_SAMPLES:-512}"
A3_TOTAL_MB="${A3_TOTAL_MB:-128}"
A5_FAULTS_PER_THREAD="${A5_FAULTS_PER_THREAD:-8192}"
WORKING_SET_MB="${WORKING_SET_MB:-512}"

RUN_ID="${RUN_ID:-uffd-$(date +%Y%m%d-%H%M%S)}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty. Choose a new RUN_ID/OUT_DIR or set RESUME=1." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"
: > "${MANIFEST_FILE}"

if [[ ! -x "${PROBE_BIN}" ]]; then
  echo "Error: ${PROBE_BIN} not found. Build it first." >&2
  exit 1
fi

BIN_SHA="$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest()[:16])' "${PROBE_BIN}")"

# Capture system/kernel environment for config_fingerprint (P1-1)
ENV_KERNEL="$(uname -r)"
ENV_THP="$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo unknown)"
ENV_GOVERNOR="$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown)"
ENV_NO_TURBO="$(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null || echo unknown)"
ENV_PAGE_CLUSTER="$(cat /proc/sys/vm/page-cluster 2>/dev/null || echo unknown)"

run_probe() {
  local tag="$1"
  local rep="$2"
  shift 2
  local seed=$((42 + rep))
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"

  if [[ "${RESUME:-0}" == "1" && -s "${out_file}" ]]; then
    if python3 - "${out_file}" "${tag}" "${rep}" "${seed}" "${BIN_SHA}" \
      "${ENV_KERNEL}" "${ENV_THP}" "${ENV_GOVERNOR}" "${ENV_NO_TURBO}" "${ENV_PAGE_CLUSTER}" "$@" <<'PY'
import json, sys
out_file, tag, rep_s, seed_s, sha, kern, thp, gov, no_turbo, pc = sys.argv[1:11]
cli_args = sys.argv[11:]
expected_gc = {
    "case_tag": tag,
    "bin_sha256": sha,
    "cli_args": cli_args,
    "env": {
        "kernel": kern,
        "thp": thp,
        "governor": gov,
        "no_turbo": no_turbo,
        "page_cluster": pc,
    },
}
expected_fp = {
    "group_config": expected_gc,
    "repeat": int(rep_s),
    "seed": int(seed_s),
}
try:
    with open(out_file) as f:
        d = json.load(f)
except Exception:
    sys.exit(1)
sys.exit(0 if d.get("config_fingerprint") == expected_fp else 1)
PY
    then
      echo "[skip] ${tag}__r${rep} (fingerprint match)"
      return 0
    else
      echo "[rerun] ${tag}__r${rep} (fingerprint mismatch)"
    fi
  fi

  echo "[run] ${tag}__r${rep}"
  local raw_json
  raw_json="$("${PROBE_BIN}" "$@" --seed "${seed}")"
  python3 - "${tag}" "${rep}" "${seed}" "${BIN_SHA}" "${out_file}" "${raw_json}" \
    "${ENV_KERNEL}" "${ENV_THP}" "${ENV_GOVERNOR}" "${ENV_NO_TURBO}" "${ENV_PAGE_CLUSTER}" "$@" <<'PY'
import json, sys
tag, rep_s, seed_s, sha, out_file, raw, kern, thp, gov, no_turbo, pc = sys.argv[1:12]
cli_args = sys.argv[12:]
d = json.loads(raw)
gc = {
    "case_tag": tag,
    "bin_sha256": sha,
    "cli_args": cli_args,
    "env": {
        "kernel": kern,
        "thp": thp,
        "governor": gov,
        "no_turbo": no_turbo,
        "page_cluster": pc,
    },
}
d["case_tag"] = tag
d["repeat"] = int(rep_s)
d["seed"] = int(seed_s)
d["bin_sha256"] = sha
d["group_config"] = gc
d["config_fingerprint"] = {
    "group_config": gc,
    "repeat": int(rep_s),
    "seed": int(seed_s),
}
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== uzswap Direction A (uffd) Overhead Anatomy: ${RUN_ID} (repeats=${REPEATS}, bin=${BIN_SHA}, gov=${ENV_GOVERNOR}, no_turbo=${ENV_NO_TURBO}) ==="

# Exp A1: Registration, WP Arming, & Resident Hot-Path Tax
for ((rep=1; rep<=REPEATS; rep++)); do
  run_probe "a1__ws${WORKING_SET_MB}" "${rep}" --exp a1 --working-set-mb "${WORKING_SET_MB}"
done

# Exp A2: Single-Page Fault 4-Stage Breakdown + sigbus_copy_lz4
for mode in zeropage copy move; do
  for wait in blocking_poll hybrid_spin busy_poll_pinned; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a2__${mode}__${wait}" "${rep}" --exp a2 --mode "${mode}" --wait "${wait}" --samples "${A2_SAMPLES}"
    done
  done
done
for mode in sigbus_copy sigbus_move sigbus_copy_lz4; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_probe "a2__${mode}__sigbus_inline" "${rep}" --exp a2 --mode "${mode}" --samples "${A2_SAMPLES}"
  done
done

# Exp A2 Gap Sweep: hybrid_spin vs blocking_poll across inter-fault gaps (P0-4)
for gap in 0 10 50 200 1000; do
  for wait in hybrid_spin blocking_poll; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a2gap__copy__${wait}__g${gap}" "${rep}" \
        --exp a2 --mode copy --wait "${wait}" --samples "${A2_GAP_SAMPLES}" --fault-gap-us "${gap}"
    done
  done
done

# Exp A3: Fixed-Working-Set Multi-Page Chunk Recovery & LZ4 Analysis
for mode in copy move; do
  for with_lz4 in 0 1; do
    for cp in 1 2 4 8 16; do
      for ((rep=1; rep<=REPEATS; rep++)); do
        run_probe "a3__${mode}__lz4_${with_lz4}__cp${cp}" "${rep}" \
          --exp a3 --mode "${mode}" --wait busy_poll_pinned --with-lz4 "${with_lz4}" \
          --chunk-pages "${cp}" --a3-total-mb "${A3_TOTAL_MB}"
      done
    done
  done
done

# Exp A4: Race-Free madvise(MADV_DONTNEED) with TLB IPI Counter + Dirty Scan + WP Interaction
for threads in 1 4 8; do
  for bp in 1 4 16 64 256; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a4__t${threads}__bp${bp}__d50__active" "${rep}" \
        --exp a4 --threads "${threads}" --batch-pages "${bp}" --noise-mode active \
        --working-set-mb "${WORKING_SET_MB}" --dirty-pct 50
    done
  done
done
# Sleeping-threads control at 4T (in mm_cpumask, no active SMT/CPU contention)
for bp in 1 64; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_probe "a4__t4__bp${bp}__d50__sleeping" "${rep}" \
      --exp a4 --threads 4 --batch-pages "${bp}" --noise-mode sleeping \
      --working-set-mb "${WORKING_SET_MB}" --dirty-pct 50
  done
done
for dp in 10 100; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_probe "a4__t1__bp64__d${dp}__active" "${rep}" \
      --exp a4 --threads 1 --batch-pages 64 --noise-mode active \
      --working-set-mb "${WORKING_SET_MB}" --dirty-pct "${dp}"
  done
done

# Exp A5: Multi-Threaded Concurrent Fault Scaling using COPY across Wait Policies & Access Patterns
for topo in single_fd_1h single_fd_nh sharded_fd; do
  for wait in blocking_poll hybrid_spin; do
    for threads in 1 2 4 8; do
      for ((rep=1; rep<=REPEATS; rep++)); do
        run_probe "a5__${topo}__copy__${wait}__disjoint__t${threads}" "${rep}" \
          --exp a5 --topology "${topo}" --mode copy --wait "${wait}" \
          --access-pattern disjoint --threads "${threads}" --samples "${A5_FAULTS_PER_THREAD}"
      done
    done
  done
done
for threads in 1 2 4 8; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_probe "a5__sigbus__copy__sigbus_inline__disjoint__t${threads}" "${rep}" \
      --exp a5 --topology sigbus --mode copy --access-pattern disjoint \
      --threads "${threads}" --samples "${A5_FAULTS_PER_THREAD}"
  done
done
# Shared-region random access contention test (breaks 1:1 thread-to-shard affinity!)
for topo in sharded_fd sigbus; do
  for threads in 4 8; do
    wait_arg="hybrid_spin"
    [[ "${topo}" == "sigbus" ]] && wait_arg="sigbus_inline"
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a5__${topo}__copy__${wait_arg}__shared_random__t${threads}" "${rep}" \
        --exp a5 --topology "${topo}" --mode copy --wait "${wait_arg}" \
        --access-pattern shared_random --threads "${threads}" --samples "${A5_FAULTS_PER_THREAD}"
    done
  done
done

python3 "${SCRIPT_DIR}/summarize_uffd.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
