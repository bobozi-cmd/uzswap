#!/usr/bin/env bash
set -euo pipefail

# Host orchestration script for kernel RAM / zswap baseline benchmarks.
# - Drops HDD disk_swap from default PROFILES (still opt-in via PROFILES="... disk_swap").
# - Enforces uniform ops & warmup_ops across all profiles within each (workload, pattern, threads) group.
# - Full config fingerprint (including SWAP_TOTAL_MB, ZSWAP_MAX_POOL_PERCENT, binary SHA256)
#   and canonical group_config stored in every JSON for strict summarize.py validation.
# - Samples paired (stored_pages, pool_total_size) snapshots at peak pool occupancy.
# - Runs uzswap_fault_probe to isolate verified resident-hit vs single-page fault-in latency.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BENCH_BIN="${REPO_DIR}/build/uzswap_bench"
PROBE_BIN="${REPO_DIR}/build/uzswap_fault_probe"
DOCKER_IMAGE="${DOCKER_IMAGE:-pokeymans-base/ubuntu24-cpp17:latest}"

WORKING_SET_MB="${WORKING_SET_MB:-512}"
MEM_LIMIT_MB="${MEM_LIMIT_MB:-320}"
SWAP_TOTAL_MB="${SWAP_TOTAL_MB:-2048}"
WARMUP_OPS="${WARMUP_OPS:-131072}"
OPS="${OPS:-262144}"
SPILL_GROUP_OPS="${SPILL_GROUP_OPS:-5000}"
SPILL_GROUP_WARMUP="${SPILL_GROUP_WARMUP:-0}"
ZIPF_ALPHA="${ZIPF_ALPHA:-0.99}"
ZSWAP_MAX_POOL_PERCENT="${ZSWAP_MAX_POOL_PERCENT:-20}"
REPEATS="${REPEATS:-5}"
RUN_FAULT_PROBE="${RUN_FAULT_PROBE:-1}"
PROBE_SAMPLES="${PROBE_SAMPLES:-4096}"

PROFILES="${PROFILES:-native_ram zswap_lzo zswap_lz4 zswap_zstd}"
WORKLOADS="${WORKLOADS:-seq_read rand_uniform rand_zipf mt_zipf}"
PATTERNS="${PATTERNS:-high medium}"
MT_THREADS_LIST="${MT_THREADS_LIST:-4 8}"

RUN_ID="${RUN_ID:-$(date +%Y%m%d-%H%M%S)}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

# Protect existing files: a fresh run (RESUME!=1) refuses a non-empty OUT_DIR
# instead of deleting files. Use a fresh OUT_DIR/RUN_ID or pass RESUME=1.
if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty." >&2
  echo "Choose a new OUT_DIR / RUN_ID for a fresh run, or set RESUME=1 to resume in place." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"

if [[ ! -x "${BENCH_BIN}" ]]; then
  echo "Error: ${BENCH_BIN} not found. Build inside pokey-uzswap-run first." >&2
  exit 1
fi

BENCH_BIN_SHA="$(sha256sum "${BENCH_BIN}" | awk '{print substr($1,1,12)}')"
PROBE_BIN_SHA="none"
if [[ -x "${PROBE_BIN}" ]]; then
  PROBE_BIN_SHA="$(sha256sum "${PROBE_BIN}" | awk '{print substr($1,1,12)}')"
fi

ORIG_ZSWAP_ENABLED="$(cat /sys/module/zswap/parameters/enabled)"
ORIG_ZSWAP_COMPRESSOR="$(cat /sys/module/zswap/parameters/compressor)"
ORIG_ZSWAP_MAX_POOL="$(cat /sys/module/zswap/parameters/max_pool_percent)"

cleanup() {
  echo "[cleanup] Restoring host zswap: enabled=${ORIG_ZSWAP_ENABLED} compressor=${ORIG_ZSWAP_COMPRESSOR} max_pool_percent=${ORIG_ZSWAP_MAX_POOL}" >&2
  echo "${ORIG_ZSWAP_ENABLED}" | sudo tee /sys/module/zswap/parameters/enabled >/dev/null || true
  echo "${ORIG_ZSWAP_COMPRESSOR}" | sudo tee /sys/module/zswap/parameters/compressor >/dev/null || true
  echo "${ORIG_ZSWAP_MAX_POOL}" | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null || true
}
trap cleanup EXIT

read_vmstat_json() {
  python3 - <<'PY'
import json, os

vm = {}
with open("/proc/vmstat") as f:
    for line in f:
        k, v = line.strip().split()
        if k in ("pswpin", "pswpout", "zswpin", "zswpout", "zswpwb", "pgmajfault"):
            vm[k] = int(v)

zswap = {}
dbg = "/sys/kernel/debug/zswap"
if os.path.isdir(dbg):
    for name in ("stored_pages", "pool_total_size", "stored_incompressible_pages",
                 "written_back_pages", "reject_compress_poor", "reject_reclaim_fail"):
        p = os.path.join(dbg, name)
        if os.path.isfile(p):
            try:
                with open(p) as f:
                    zswap[name] = int(f.read().strip())
            except Exception:
                pass

print(json.dumps({"vmstat": vm, "zswap_debug": zswap}))
PY
}

configure_profile() {
  local profile="$1"
  case "${profile}" in
    native_ram|disk_swap)
      echo N | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
      ;;
    zswap_lzo)
      echo lzo | sudo tee /sys/module/zswap/parameters/compressor >/dev/null
      echo "${ZSWAP_MAX_POOL_PERCENT}" | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null
      echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
      ;;
    zswap_lz4)
      sudo modprobe lz4 2>/dev/null || true
      if ! echo lz4 | sudo tee /sys/module/zswap/parameters/compressor >/dev/null 2>&1; then
        echo "[skip] Host kernel does not support zswap compressor 'lz4'" >&2
        return 1
      fi
      echo "${ZSWAP_MAX_POOL_PERCENT}" | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null
      echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
      ;;
    zswap_zstd)
      sudo modprobe zstd 2>/dev/null || true
      if ! echo zstd | sudo tee /sys/module/zswap/parameters/compressor >/dev/null 2>&1; then
        echo "[skip] Host kernel does not support zswap compressor 'zstd'" >&2
        return 1
      fi
      echo "${ZSWAP_MAX_POOL_PERCENT}" | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null
      echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
      ;;
    *)
      echo "Unknown profile: ${profile}" >&2
      return 1
      ;;
  esac
  return 0
}

matches_fingerprint() {
  local file="$1"
  local expected="$2"
  [[ -s "${file}" ]] || return 1
  python3 - "${file}" "${expected}" <<'PY'
import json, sys
try:
    with open(sys.argv[1]) as f:
        d = json.load(f)
    sys.exit(0 if d.get("config_fingerprint") == sys.argv[2] else 1)
except Exception:
    sys.exit(1)
PY
}

# Sample paired (pool_total_size, stored_pages) snapshots from /sys/kernel/debug/zswap.
# Only updates the recorded snapshot as an atomic pair whenever pool_total_size reaches a new peak.
start_zswap_sampler() {
  local sample_file="$1"
  sudo python3 - "${sample_file}" >/dev/null 2>&1 <<'PY' &
import json, os, signal, sys, time

out_path = sys.argv[1]
stop = False
def on_term(sig, frame):
    global stop
    stop = True
signal.signal(signal.SIGTERM, on_term)

dbg = "/sys/kernel/debug/zswap"
best = {
    "peak_pool_total_size": 0,
    "stored_pages_at_peak_pool": 0,
    "stored_incompressible_at_peak_pool": 0,
}

def read_int(name):
    try:
        with open(os.path.join(dbg, name)) as f:
            return int(f.read().strip())
    except Exception:
        return 0

def flush():
    tmp = out_path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(best, f)
    os.replace(tmp, out_path)

flush()
while not stop:
    if os.path.isdir(dbg):
        # Read back-to-back in the same tick to keep (pool_total_size, stored_pages) paired.
        pool_sz = read_int("pool_total_size")
        stored = read_int("stored_pages")
        incomp = read_int("stored_incompressible_pages")
        if pool_sz > best["peak_pool_total_size"]:
            best["peak_pool_total_size"] = pool_sz
            best["stored_pages_at_peak_pool"] = stored
            best["stored_incompressible_at_peak_pool"] = incomp
            flush()
    time.sleep(0.05)

flush()
PY
  echo $!
}

run_case() {
  local profile="$1"
  local workload="$2"
  local pattern="$3"
  local threads="$4"
  local rep="$5"

  local ops_for_group="${OPS}"
  local warmup_for_group="${WARMUP_OPS}"
  if [[ "${pattern}" == "incompressible" || ( "${pattern}" == "medium" && "${workload}" == "rand_uniform" ) ]]; then
    ops_for_group="${SPILL_GROUP_OPS}"
    warmup_for_group="${SPILL_GROUP_WARMUP}"
  fi

  local docker_mem_args=()
  local mem_limit_label="unlimited"
  local swap_total_label="unlimited"
  local zswap_pool_pct_label="disabled"
  if [[ "${profile}" != "native_ram" ]]; then
    docker_mem_args+=(--memory="${MEM_LIMIT_MB}m" --memory-swap="${SWAP_TOTAL_MB}m")
    mem_limit_label="${MEM_LIMIT_MB}MiB"
    swap_total_label="${SWAP_TOTAL_MB}MiB"
  fi
  if [[ "${profile}" == zswap_* ]]; then
    zswap_pool_pct_label="${ZSWAP_MAX_POOL_PERCENT}"
  fi

  local seed=$((42 + rep))
  local case_name="${profile}__${workload}__${pattern}__t${threads}__r${rep}"
  local out_file="${OUT_DIR}/${case_name}.json"
  local fp="v3|${profile}|${workload}|${pattern}|t${threads}|r${rep}|ws${WORKING_SET_MB}|mem${mem_limit_label}|swap${swap_total_label}|zpct${zswap_pool_pct_label}|w${warmup_for_group}|ops${ops_for_group}|a${ZIPF_ALPHA}|s${seed}|bin${BENCH_BIN_SHA}"

  printf '%s\n' "${out_file##*/}" >> "${MANIFEST_FILE}"

  if [[ "${RESUME:-0}" == "1" ]] && matches_fingerprint "${out_file}" "${fp}"; then
    echo "[skip] ${case_name} (config verified)"
    return 0
  fi

  echo "[run] ${case_name} (ws=${WORKING_SET_MB}MiB mem=${mem_limit_label} warmup=${warmup_for_group} ops=${ops_for_group})"

  local before_stats after_stats bench_json sample_tmp sampler_pid
  before_stats="$(sudo bash -c "$(declare -f read_vmstat_json); read_vmstat_json")"
  sample_tmp="$(mktemp /tmp/uzswap_pool_sample.XXXXXX.json)"
  sampler_pid="$(start_zswap_sampler "${sample_tmp}")"

  bench_json="$(docker run --rm \
    "${docker_mem_args[@]}" \
    -v "${REPO_DIR}:/workspace:ro" \
    "${DOCKER_IMAGE}" \
    /workspace/build/uzswap_bench \
      --working-set-mb "${WORKING_SET_MB}" \
      --workload "${workload}" \
      --pattern "${pattern}" \
      --threads "${threads}" \
      --warmup-ops "${warmup_for_group}" \
      --ops "${ops_for_group}" \
      --zipf-alpha "${ZIPF_ALPHA}" \
      --seed "${seed}")"

  sudo kill -TERM "${sampler_pid}" 2>/dev/null || true
  wait "${sampler_pid}" 2>/dev/null || true
  after_stats="$(sudo bash -c "$(declare -f read_vmstat_json); read_vmstat_json")"

  python3 - "${profile}" "${mem_limit_label}" "${swap_total_label}" "${zswap_pool_pct_label}" \
            "${BENCH_BIN_SHA}" "${rep}" "${fp}" "${out_file}" \
            "${before_stats}" "${after_stats}" "${sample_tmp}" "${bench_json}" <<'PY'
import json, os, sys

(profile, mem_limit, swap_total, zswap_pct, bin_sha, rep_s, fp, out_file,
 before_s, after_s, sample_path, bench_s) = sys.argv[1:13]
before = json.loads(before_s)
after = json.loads(after_s)
bench = json.loads(bench_s)

peaks = {}
if os.path.isfile(sample_path) and os.path.getsize(sample_path) > 0:
    with open(sample_path) as f:
        peaks = json.load(f)

vm_delta = {k: v - before["vmstat"].get(k, 0) for k, v in after["vmstat"].items()}
z_delta = {k: v - before["zswap_debug"].get(k, 0) for k, v in after["zswap_debug"].items()}

bench["profile"] = profile
bench["mem_limit"] = mem_limit
bench["swap_total"] = swap_total
bench["zswap_max_pool_percent"] = zswap_pct
bench["bin_sha256"] = bin_sha
bench["repeat"] = int(rep_s)
bench["config_fingerprint"] = fp
bench["group_config"] = {
    "profile": profile,
    "workload": bench.get("workload"),
    "pattern": bench.get("pattern"),
    "threads": bench.get("threads"),
    "working_set_mb": bench.get("working_set_mb"),
    "mem_limit": mem_limit,
    "swap_total": swap_total,
    "zswap_max_pool_percent": zswap_pct,
    "warmup_ops": bench.get("warmup_ops"),
    "ops": bench.get("ops"),
    "write_ratio": bench.get("write_ratio"),
    "zipf_alpha": bench.get("zipf_alpha"),
    "bin_sha256": bin_sha,
}
bench["kernel_vmstat_delta"] = vm_delta
bench["zswap_debug_delta"] = z_delta
bench["zswap_pool_peaks"] = peaks
pool_sz = peaks.get("peak_pool_total_size", 0)
stored_at_peak = peaks.get("stored_pages_at_peak_pool", 0)
if pool_sz > 0 and stored_at_peak > 0:
    bench["effective_pool_ratio"] = round((stored_at_peak * 4096.0) / pool_sz, 3)
else:
    bench["effective_pool_ratio"] = None

with open(out_file, "w") as f:
    json.dump(bench, f, indent=2)
PY
  sudo rm -f "${sample_tmp}"
}

run_fault_probe() {
  local profile="$1"
  local pattern="$2"
  local rep="$3"
  [[ -x "${PROBE_BIN}" ]] || return 0
  [[ "${profile}" == "native_ram" ]] && return 0

  local seed=$((100 + rep))
  local out_file="${OUT_DIR}/fault_probe__${profile}__${pattern}__r${rep}.json"
  local fp="probe_v2|${profile}|${pattern}|r${rep}|ws${WORKING_SET_MB}|mem${MEM_LIMIT_MB}MiB|swap${SWAP_TOTAL_MB}MiB|zpct${ZSWAP_MAX_POOL_PERCENT}|s${PROBE_SAMPLES}|seed${seed}|bin${PROBE_BIN_SHA}"

  printf '%s\n' "${out_file##*/}" >> "${MANIFEST_FILE}"

  if [[ "${RESUME:-0}" == "1" ]] && matches_fingerprint "${out_file}" "${fp}"; then
    echo "[skip] fault_probe__${profile}__${pattern}__r${rep}"
    return 0
  fi

  echo "[probe] fault_probe__${profile}__${pattern}__r${rep} (ws=${WORKING_SET_MB}MiB mem=${MEM_LIMIT_MB}MiB samples=${PROBE_SAMPLES})"

  local before_stats after_stats probe_json
  before_stats="$(sudo bash -c "$(declare -f read_vmstat_json); read_vmstat_json")"
  probe_json="$(docker run --rm \
    --memory="${MEM_LIMIT_MB}m" --memory-swap="${SWAP_TOTAL_MB}m" \
    -v "${REPO_DIR}:/workspace:ro" \
    "${DOCKER_IMAGE}" \
    /workspace/build/uzswap_fault_probe \
      --working-set-mb "${WORKING_SET_MB}" \
      --pattern "${pattern}" \
      --samples "${PROBE_SAMPLES}" \
      --seed "${seed}")"
  after_stats="$(sudo bash -c "$(declare -f read_vmstat_json); read_vmstat_json")"

  python3 - "${profile}" "${MEM_LIMIT_MB}MiB" "${SWAP_TOTAL_MB}MiB" "${ZSWAP_MAX_POOL_PERCENT}" \
            "${PROBE_BIN_SHA}" "${PROBE_SAMPLES}" "${rep}" "${fp}" "${out_file}" \
            "${before_stats}" "${after_stats}" "${probe_json}" <<'PY'
import json, sys

(profile, mem_limit, swap_total, zswap_pct, bin_sha, req_samples, rep_s, fp, out_file,
 before_s, after_s, probe_s) = sys.argv[1:13]
before = json.loads(before_s)
after = json.loads(after_s)
probe = json.loads(probe_s)
probe["kind"] = "fault_probe"
probe["profile"] = profile
probe["mem_limit"] = mem_limit
probe["swap_total"] = swap_total
probe["zswap_max_pool_percent"] = zswap_pct
probe["bin_sha256"] = bin_sha
probe["repeat"] = int(rep_s)
probe["config_fingerprint"] = fp
probe["group_config"] = {
    "kind": "fault_probe",
    "profile": profile,
    "pattern": probe.get("pattern"),
    "working_set_mb": probe.get("working_set_mb"),
    "mem_limit": mem_limit,
    "swap_total": swap_total,
    "zswap_max_pool_percent": zswap_pct,
    "requested_samples": int(req_samples),
    "bin_sha256": bin_sha,
}
probe["kernel_vmstat_delta"] = {k: v - before["vmstat"].get(k, 0) for k, v in after["vmstat"].items()}
with open(out_file, "w") as f:
    json.dump(probe, f, indent=2)
PY
}

echo "=== uzswap kernel baseline run: ${RUN_ID} (repeats=${REPEATS}, bin=${BENCH_BIN_SHA}) ==="
echo "Output directory: ${OUT_DIR}"

# Build fresh manifest for this exact run's matrix (never deletes unrelated files).
: > "${MANIFEST_FILE}"

for profile in ${PROFILES}; do
  if ! configure_profile "${profile}"; then
    continue
  fi
  for workload in ${WORKLOADS}; do
    for pattern in ${PATTERNS}; do
      if [[ "${workload}" == "mt_zipf" ]]; then
        for t in ${MT_THREADS_LIST}; do
          for ((rep=1; rep<=REPEATS; rep++)); do
            run_case "${profile}" "${workload}" "${pattern}" "${t}" "${rep}"
          done
        done
      else
        for ((rep=1; rep<=REPEATS; rep++)); do
          run_case "${profile}" "${workload}" "${pattern}" 1 "${rep}"
        done
      fi
    done
  done

  if [[ "${RUN_FAULT_PROBE}" == "1" ]]; then
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_fault_probe "${profile}" "high" "${rep}"
    done
  fi
done

python3 "${SCRIPT_DIR}/summarize.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
