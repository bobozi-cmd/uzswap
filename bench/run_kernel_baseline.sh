#!/usr/bin/env bash
set -euo pipefail

# Host orchestration script for kernel RAM / disk swap / zswap baseline benchmarks.
# Compiles inside pokey-uzswap-run (or uses existing build/uzswap_bench) and runs
# each matrix cell inside a fresh ephemeral Docker container with cgroup v2 limits.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BENCH_BIN="${REPO_DIR}/build/uzswap_bench"
DOCKER_IMAGE="${DOCKER_IMAGE:-pokeymans-base/ubuntu24-cpp17:latest}"

WORKING_SET_MB="${WORKING_SET_MB:-512}"
MEM_LIMIT_MB="${MEM_LIMIT_MB:-320}"
SWAP_TOTAL_MB="${SWAP_TOTAL_MB:-2048}"
OPS="${OPS:-100000}"
ZIPF_ALPHA="${ZIPF_ALPHA:-0.99}"
ZSWAP_MAX_POOL_PERCENT="${ZSWAP_MAX_POOL_PERCENT:-20}"

PROFILES="${PROFILES:-native_ram disk_swap zswap_lzo zswap_lz4 zswap_zstd}"
WORKLOADS="${WORKLOADS:-seq_read rand_uniform rand_zipf mt_zipf}"
PATTERNS="${PATTERNS:-high medium incompressible}"
MT_THREADS_LIST="${MT_THREADS_LIST:-4 8}"

RUN_ID="${RUN_ID:-$(date +%Y%m%d-%H%M%S)}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"
mkdir -p "${OUT_DIR}"

if [[ ! -x "${BENCH_BIN}" ]]; then
  echo "Error: ${BENCH_BIN} not found or not executable. Build it first inside pokey-uzswap-run." >&2
  exit 1
fi

# Save original zswap sysfs parameters and restore unconditionally on exit.
ORIG_ZSWAP_ENABLED="$(cat /sys/module/zswap/parameters/enabled)"
ORIG_ZSWAP_COMPRESSOR="$(cat /sys/module/zswap/parameters/compressor)"
ORIG_ZSWAP_MAX_POOL="$(cat /sys/module/zswap/parameters/max_pool_percent)"

cleanup() {
  echo "[cleanup] Restoring host zswap parameters: enabled=${ORIG_ZSWAP_ENABLED} compressor=${ORIG_ZSWAP_COMPRESSOR} max_pool_percent=${ORIG_ZSWAP_MAX_POOL}" >&2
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

run_case() {
  local profile="$1"
  local workload="$2"
  local pattern="$3"
  local threads="$4"

  local case_name="${profile}__${workload}__${pattern}__t${threads}"
  local out_file="${OUT_DIR}/${case_name}.json"

  if [[ "${RESUME:-0}" == "1" && -s "${out_file}" ]]; then
    echo "[skip] ${case_name} (already exists)"
    return 0
  fi

  local docker_mem_args=()
  local mem_limit_label="unlimited"
  if [[ "${profile}" != "native_ram" ]]; then
    docker_mem_args+=(--memory="${MEM_LIMIT_MB}m" --memory-swap="${SWAP_TOTAL_MB}m")
    mem_limit_label="${MEM_LIMIT_MB}MiB"
  fi

  local ops_for_case="${OPS}"
  # Disk swap I/O (and zswap writeback-to-disk on medium/incompressible random scans)
  # is orders of magnitude slower than pure RAM/zswap hits; cap ops on disk-bound cases.
  if [[ "${profile}" == "disk_swap" || ( "${profile}" == zswap_* && "${pattern}" == "incompressible" ) ]]; then
    if [[ "${workload}" == "seq_read" || "${workload}" == "seq_rw" ]]; then
      ops_for_case="${DISK_SEQ_OPS:-50000}"
    else
      ops_for_case="${DISK_OPS:-5000}"
    fi
  elif [[ "${profile}" == zswap_* && "${pattern}" == "medium" && "${workload}" == "rand_uniform" ]]; then
    ops_for_case="${DISK_OPS:-5000}"
  fi

  echo "[run] ${case_name} (ws=${WORKING_SET_MB}MiB mem=${mem_limit_label} ops=${ops_for_case})"

  local before_stats after_stats bench_json
  before_stats="$(sudo bash -c "$(declare -f read_vmstat_json); read_vmstat_json")"

  bench_json="$(docker run --rm \
    "${docker_mem_args[@]}" \
    -v "${REPO_DIR}:/workspace:ro" \
    "${DOCKER_IMAGE}" \
    /workspace/build/uzswap_bench \
      --working-set-mb "${WORKING_SET_MB}" \
      --workload "${workload}" \
      --pattern "${pattern}" \
      --threads "${threads}" \
      --ops "${ops_for_case}" \
      --zipf-alpha "${ZIPF_ALPHA}")"

  after_stats="$(sudo bash -c "$(declare -f read_vmstat_json); read_vmstat_json")"

  python3 - "${profile}" "${mem_limit_label}" "${out_file}" "${before_stats}" "${after_stats}" "${bench_json}" <<'PY'
import json, sys

profile, mem_limit, out_file, before_s, after_s, bench_s = sys.argv[1:7]
before = json.loads(before_s)
after = json.loads(after_s)
bench = json.loads(bench_s)

vm_delta = {}
for k, v in after["vmstat"].items():
    vm_delta[k] = v - before["vmstat"].get(k, 0)

z_delta = {}
for k, v in after["zswap_debug"].items():
    z_delta[k] = v - before["zswap_debug"].get(k, 0)

# Note: stored_pages / pool_total_size are instantaneous gauges; they drop once the
# ephemeral container exits, so we record vmstat zswpin/zswpout/zswpwb deltas as well
# as any non-zero debugfs counters.
bench["profile"] = profile
bench["mem_limit"] = mem_limit
bench["kernel_vmstat_delta"] = vm_delta
bench["zswap_debug_after"] = after["zswap_debug"]
bench["zswap_debug_delta"] = z_delta

with open(out_file, "w") as f:
    json.dump(bench, f, indent=2)
PY
}

echo "=== uzswap kernel baseline run: ${RUN_ID} ==="
echo "Output directory: ${OUT_DIR}"

for profile in ${PROFILES}; do
  if ! configure_profile "${profile}"; then
    continue
  fi
  for workload in ${WORKLOADS}; do
    for pattern in ${PATTERNS}; do
      if [[ "${workload}" == "mt_zipf" ]]; then
        for t in ${MT_THREADS_LIST}; do
          run_case "${profile}" "${workload}" "${pattern}" "${t}"
        done
      else
        run_case "${profile}" "${workload}" "${pattern}" 1
      fi
    done
  done
done

python3 "${SCRIPT_DIR}/summarize.py" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
