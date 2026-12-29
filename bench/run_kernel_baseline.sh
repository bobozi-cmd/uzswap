#!/usr/bin/env bash
set -euo pipefail

# Host orchestration script for kernel RAM / zswap baseline benchmarks.
# - Drops HDD disk_swap from default PROFILES (still opt-in via PROFILES="... disk_swap").
# - Enforces uniform ops & warmup_ops across all profiles within each (workload, pattern, threads) group.
# - Supports repeated runs (REPEATS=5 by default) and config-fingerprint verified RESUME=1.
# - Samples /sys/kernel/debug/zswap peak pool size while containers are running.
# - Also runs uzswap_fault_probe to isolate pure resident-hit vs single-page fault-in latency.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BENCH_BIN="${REPO_DIR}/build/uzswap_bench"
PROBE_BIN="${REPO_DIR}/build/uzswap_fault_probe"
DOCKER_IMAGE="${DOCKER_IMAGE:-pokeymans-base/ubuntu24-cpp17:latest}"

WORKING_SET_MB="${WORKING_SET_MB:-512}"
MEM_LIMIT_MB="${MEM_LIMIT_MB:-320}"
SWAP_TOTAL_MB="${SWAP_TOTAL_MB:-2048}"
# 512 MiB = 131,072 pages: 1 full pass warmup + 2 full passes (262,144 ops) timed measurement
WARMUP_OPS="${WARMUP_OPS:-131072}"
OPS="${OPS:-262144}"
# Uniform cap for disk-bound groups (incompressible / medium rand_uniform) applied to ALL profiles in that group
SPILL_GROUP_OPS="${SPILL_GROUP_OPS:-5000}"
SPILL_GROUP_WARMUP="${SPILL_GROUP_WARMUP:-0}"
ZIPF_ALPHA="${ZIPF_ALPHA:-0.99}"
ZSWAP_MAX_POOL_PERCENT="${ZSWAP_MAX_POOL_PERCENT:-20}"
REPEATS="${REPEATS:-5}"
RUN_FAULT_PROBE="${RUN_FAULT_PROBE:-1}"
PROBE_SAMPLES="${PROBE_SAMPLES:-4096}"

# Default focuses on native_ram vs kernel zswap (disk_swap archived in v1 baseline)
PROFILES="${PROFILES:-native_ram zswap_lzo zswap_lz4 zswap_zstd}"
WORKLOADS="${WORKLOADS:-seq_read rand_uniform rand_zipf mt_zipf}"
PATTERNS="${PATTERNS:-high medium}"
MT_THREADS_LIST="${MT_THREADS_LIST:-4 8}"

RUN_ID="${RUN_ID:-$(date +%Y%m%d-%H%M%S)}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"
mkdir -p "${OUT_DIR}"

if [[ ! -x "${BENCH_BIN}" ]]; then
  echo "Error: ${BENCH_BIN} not found. Build inside pokey-uzswap-run first." >&2
  exit 1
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
    for name in ("stored_pages", "pool_total_size", "same_filled_pages",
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

# Check whether an existing JSON matches the exact expected config fingerprint.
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

# Sample /sys/kernel/debug/zswap peak gauges in background while a container runs.
# Redirect stdout/stderr so command substitution does not block waiting for the daemon.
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
peaks = {"peak_stored_pages": 0, "peak_pool_total_size": 0, "peak_stored_incompressible_pages": 0}
def flush():
    tmp = out_path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(peaks, f)
    os.replace(tmp, out_path)

flush()
while not stop:
    changed = False
    if os.path.isdir(dbg):
        for k, fname in (("peak_stored_pages", "stored_pages"),
                         ("peak_pool_total_size", "pool_total_size"),
                         ("peak_stored_incompressible_pages", "stored_incompressible_pages")):
            p = os.path.join(dbg, fname)
            try:
                with open(p) as f:
                    v = int(f.read().strip())
                if v > peaks[k]:
                    peaks[k] = v
                    changed = True
            except Exception:
                pass
    if changed:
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

  # Determine UNIFORM ops & warmup_ops for this (workload, pattern, threads) group
  # so every profile in the same comparison group executes the exact same trajectory.
  local ops_for_group="${OPS}"
  local warmup_for_group="${WARMUP_OPS}"
  if [[ "${pattern}" == "incompressible" || ( "${pattern}" == "medium" && "${workload}" == "rand_uniform" ) ]]; then
    ops_for_group="${SPILL_GROUP_OPS}"
    warmup_for_group="${SPILL_GROUP_WARMUP}"
  fi

  local docker_mem_args=()
  local mem_limit_label="unlimited"
  if [[ "${profile}" != "native_ram" ]]; then
    docker_mem_args+=(--memory="${MEM_LIMIT_MB}m" --memory-swap="${SWAP_TOTAL_MB}m")
    mem_limit_label="${MEM_LIMIT_MB}MiB"
  fi

  local seed=$((42 + rep))
  local case_name="${profile}__${workload}__${pattern}__t${threads}__r${rep}"
  local out_file="${OUT_DIR}/${case_name}.json"
  local fp="v2|${profile}|${workload}|${pattern}|t${threads}|r${rep}|ws${WORKING_SET_MB}|mem${mem_limit_label}|w${warmup_for_group}|ops${ops_for_group}|a${ZIPF_ALPHA}|s${seed}"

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

  python3 - "${profile}" "${mem_limit_label}" "${rep}" "${fp}" "${out_file}" \
            "${before_stats}" "${after_stats}" "${sample_tmp}" "${bench_json}" <<'PY'
import json, os, sys

profile, mem_limit, rep_s, fp, out_file, before_s, after_s, sample_path, bench_s = sys.argv[1:10]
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
bench["repeat"] = int(rep_s)
bench["config_fingerprint"] = fp
bench["kernel_vmstat_delta"] = vm_delta
bench["zswap_debug_delta"] = z_delta
bench["zswap_pool_peaks"] = peaks
if peaks.get("peak_pool_total_size", 0) > 0 and peaks.get("peak_stored_pages", 0) > 0:
    bench["effective_pool_ratio"] = round(
        (peaks["peak_stored_pages"] * 4096.0) / peaks["peak_pool_total_size"], 3
    )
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
  local fp="probe_v1|${profile}|${pattern}|r${rep}|ws${WORKING_SET_MB}|mem${MEM_LIMIT_MB}|s${PROBE_SAMPLES}|seed${seed}"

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

  python3 - "${profile}" "${MEM_LIMIT_MB}MiB" "${rep}" "${fp}" "${out_file}" \
            "${before_stats}" "${after_stats}" "${probe_json}" <<'PY'
import json, sys

profile, mem_limit, rep_s, fp, out_file, before_s, after_s, probe_s = sys.argv[1:9]
before = json.loads(before_s)
after = json.loads(after_s)
probe = json.loads(probe_s)
probe["kind"] = "fault_probe"
probe["profile"] = profile
probe["mem_limit"] = mem_limit
probe["repeat"] = int(rep_s)
probe["config_fingerprint"] = fp
probe["kernel_vmstat_delta"] = {k: v - before["vmstat"].get(k, 0) for k, v in after["vmstat"].items()}
with open(out_file, "w") as f:
    json.dump(probe, f, indent=2)
PY
}

echo "=== uzswap kernel baseline run: ${RUN_ID} (repeats=${REPEATS}) ==="
echo "Output directory: ${OUT_DIR}"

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

python3 "${SCRIPT_DIR}/summarize.py" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
