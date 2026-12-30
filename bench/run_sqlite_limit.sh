#!/usr/bin/env bash
set -euo pipefail

# N-22 SQLite 16KB/32KB Page Cache Extreme Performance Exploration Runner
# Runs on ub26-y7000 with locked CPU frequency (performance + no_turbo=1) and
# strict cgroup v2 MemoryMax=256M for BOTH kernel zswap_lz4 and uffd engines.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BIN="${BIN:-${REPO_DIR}/build/uzswap_sqlite_limit}"

REPEATS="${REPEATS:-3}"
DB_MB="${DB_MB:-512}"
PAGE_SIZE="${PAGE_SIZE:-16384}"
CGROUP_MB="${CGROUP_MB:-256}"
UFFD_BUDGET_MB="${UFFD_BUDGET_MB:-224}"
DB_PATH="${DB_PATH:-${REPO_DIR}/bench/results/uzswap_n22_${DB_MB}m_p${PAGE_SIZE}.db}"

RUN_ID="${RUN_ID:-n22-sqlite-v1}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"
: > "${MANIFEST_FILE}"

if [[ ! -x "${BIN}" ]]; then
  echo "Error: ${BIN} not found. Build it first." >&2
  exit 1
fi

BIN_SHA="$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest()[:16])' "${BIN}")"
ORIG_PC="$(sysctl -n vm.page-cluster)"

restore_env() {
  sudo sysctl -qw "vm.page-cluster=${ORIG_PC}" 2>/dev/null || true
  for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo powersave | sudo tee "$g" >/dev/null 2>&1 || true
  done
  echo 0 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null 2>&1 || true
}
trap restore_env EXIT

# Build DB once if missing
if [[ ! -f "${DB_PATH}" ]]; then
  echo "=== Building ${DB_MB} MiB SQLite DB (page_size=${PAGE_SIZE}) at ${DB_PATH} ==="
  "${BIN}" --init-db --db "${DB_PATH}" --db-mb "${DB_MB}" --page-size "${PAGE_SIZE}" --seed 42
fi

# Lock CPU frequency
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
  echo performance | sudo tee "$g" >/dev/null
done
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null

# Enable kernel zswap_lz4
echo lz4 | sudo tee /sys/module/zswap/parameters/compressor >/dev/null
echo 20 | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null
echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null

ENV_KERNEL="$(uname -r)"
ENV_THP="$(cat /sys/kernel/mm/transparent_hugepage/enabled)"
ENV_GOVERNOR="$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)"
ENV_NO_TURBO="$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)"

read_vmstat() {
  awk '/^(zswpin|zswpout|pswpin|pswpout|swap_ra|swap_ra_hit) / {print $1"="$2}' /proc/vmstat
}

run_case() {
  local tag="$1"
  local pc="$2"
  local rep="$3"
  shift 3
  local seed=$((42 + rep))
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"

  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep}"

  local vm_b vm_a raw_json
  vm_b="$(read_vmstat)"
  raw_json="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=${CGROUP_MB}M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${BIN}" --db "${DB_PATH}" --db-mb "${DB_MB}" --page-size "${PAGE_SIZE}" \
    --budget-mb "${UFFD_BUDGET_MB}" "$@" --seed "${seed}")"
  vm_a="$(read_vmstat)"

  python3 - "${tag}" "${rep}" "${seed}" "${BIN_SHA}" "${out_file}" "${raw_json}" \
    "${ENV_KERNEL}" "${ENV_THP}" "${ENV_GOVERNOR}" "${ENV_NO_TURBO}" "${pc}" "${CGROUP_MB}" "${vm_b}" "${vm_a}" <<'PY'
import json, sys
tag, rep_s, seed_s, sha, out_file, raw, kern, thp, gov, no_turbo, pc, cg_mb, vm_b, vm_a = sys.argv[1:15]
def parse_vm(s):
    res = {}
    for line in s.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            res[k] = int(v)
    return res
b, a = parse_vm(vm_b), parse_vm(vm_a)
d = json.loads(raw)
d["case_tag"] = tag
d["repeat"] = int(rep_s)
d["seed"] = int(seed_s)
d["bin_sha256"] = sha
d["page_cluster"] = int(pc)
d["cgroup_mb"] = int(cg_mb)
d["vmstat_delta"] = {k: a.get(k, 0) - b.get(k, 0) for k in set(a) | set(b)}
d["group_config"] = {
    "case_tag": tag, "bin_sha256": sha, "workload": d["workload"],
    "cgroup_mb": int(cg_mb), "page_size": d["page_size"],
    "env": {"kernel": kern, "thp": thp, "governor": gov, "no_turbo": no_turbo, "page_cluster": pc},
}
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== N-22 SQLite Extreme Benchmark (${DB_MB}MiB DB, page=${PAGE_SIZE}, cgroup=${CGROUP_MB}MiB, N=${REPEATS}) ==="

for wl in w1_scan w2_range w3_oltp w4_zipf; do
  # 1. Kernel baselines (pc=0 and default pc=3)
  for pc in 0 3; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_case "n22__kernel_pc${pc}__${wl}" "${pc}" "${rep}" --backend kernel --workload "${wl}"
    done
  done

  # 2. Full uffd cross_thread (LZ4, async evict, WP clean skip)
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "n22__uffd_cross_lz4__${wl}" 0 "${rep}" --backend uffd --mode cross_thread --compressor lz4 --async-evict 1 --clean-skip 1 --workload "${wl}"
  done

  # 3. Full uffd sigbus (LZ4, async evict, WP clean skip)
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "n22__uffd_sigbus_lz4__${wl}" 0 "${rep}" --backend uffd --mode sigbus --compressor lz4 --async-evict 1 --clean-skip 1 --workload "${wl}"
  done

  # 4. Zstd level 1 with sigbus (higher compression -> more resident pages in same 256 MiB!)
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "n22__uffd_sigbus_zstd__${wl}" 0 "${rep}" --backend uffd --mode sigbus --compressor zstd --async-evict 1 --clean-skip 1 --workload "${wl}"
  done

  # 5. Ablations on cross_thread LZ4: no_async and no_clean_skip
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "n22__ablate_no_async__${wl}" 0 "${rep}" --backend uffd --mode cross_thread --compressor lz4 --async-evict 0 --clean-skip 1 --workload "${wl}"
  done
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "n22__ablate_no_clean_skip__${wl}" 0 "${rep}" --backend uffd --mode cross_thread --compressor lz4 --async-evict 1 --clean-skip 0 --workload "${wl}"
  done
done

python3 "${SCRIPT_DIR}/summarize_sqlite_limit.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
