#!/usr/bin/env bash
set -euo pipefail

# Exp A6 host runner (runs on ub26-y7000):
# Compares kernel zswap_lz4 (cgroup v2 memory.max=160MiB, page-cluster=0 and =3)
# vs userspace uffd (total RAM budget = 160MiB, chunk_pages = 1,2,4,8,16)
# across identical traces (seq_scan, block_16k, rand_zipf) with fixed CPU frequency.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
A6_BIN="${A6_BIN:-${REPO_DIR}/build/uzswap_a6_bench}"

REPEATS="${REPEATS:-3}"
WS_MB="${WS_MB:-256}"
BUDGET_MB="${BUDGET_MB:-160}"
WARMUP_OPS="${WARMUP_OPS:-65536}"
OPS="${OPS:-131072}"

RUN_ID="${RUN_ID:-a6-v1}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"
: > "${MANIFEST_FILE}"

if [[ ! -x "${A6_BIN}" ]]; then
  echo "Error: ${A6_BIN} not found. Build it first." >&2
  exit 1
fi

BIN_SHA="$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest()[:16])' "${A6_BIN}")"
ORIG_PC="$(sysctl -n vm.page-cluster)"

restore_env() {
  sudo sysctl -qw "vm.page-cluster=${ORIG_PC}" 2>/dev/null || true
  for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo powersave | sudo tee "$g" >/dev/null 2>&1 || true
  done
  echo 0 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null 2>&1 || true
}
trap restore_env EXIT

# Lock CPU frequency for jitter-free comparison
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
  echo performance | sudo tee "$g" >/dev/null
done
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null

# Ensure kernel zswap_lz4 is enabled for kernel baseline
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

run_kernel_case() {
  local wl="$1"
  local pc="$2"
  local rep="$3"
  local seed=$((42 + rep))
  local tag="a6__kernel_zswap_lz4_pc${pc}__${wl}"
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"

  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep}"

  local vm_b vm_a raw_json
  vm_b="$(read_vmstat)"
  raw_json="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=${BUDGET_MB}M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${A6_BIN}" --backend kernel --workload "${wl}" \
    --working-set-mb "${WS_MB}" --budget-mb "${BUDGET_MB}" \
    --warmup-ops "${WARMUP_OPS}" --ops "${OPS}" --seed "${seed}")"
  vm_a="$(read_vmstat)"

  python3 - "${tag}" "${rep}" "${seed}" "${BIN_SHA}" "${out_file}" "${raw_json}" \
    "${ENV_KERNEL}" "${ENV_THP}" "${ENV_GOVERNOR}" "${ENV_NO_TURBO}" "${pc}" "${vm_b}" "${vm_a}" <<'PY'
import json, sys
tag, rep_s, seed_s, sha, out_file, raw, kern, thp, gov, no_turbo, pc, vm_b, vm_a = sys.argv[1:14]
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
d["vmstat_delta"] = {k: a.get(k, 0) - b.get(k, 0) for k in set(a) | set(b)}
d["group_config"] = {
    "case_tag": tag, "bin_sha256": sha, "workload": d["workload"],
    "backend": "kernel", "page_cluster": int(pc),
    "working_set_mb": d["working_set_mb"], "budget_mb": d["budget_mb"],
    "env": {"kernel": kern, "thp": thp, "governor": gov, "no_turbo": no_turbo, "page_cluster": pc},
}
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

run_uffd_case() {
  local wl="$1"
  local wait="$2"
  local cp="$3"
  local rep="$4"
  local seed=$((42 + rep))
  local tag="a6__uffd_${wait}_cp${cp}__${wl}"
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"

  echo "[run] ${tag}__r${rep}"
  local raw_json
  raw_json="$(sudo "${A6_BIN}" --backend uffd --workload "${wl}" --wait "${wait}" \
    --working-set-mb "${WS_MB}" --budget-mb "${BUDGET_MB}" --chunk-pages "${cp}" \
    --warmup-ops "${WARMUP_OPS}" --ops "${OPS}" --seed "${seed}")"

  python3 - "${tag}" "${rep}" "${seed}" "${BIN_SHA}" "${out_file}" "${raw_json}" \
    "${ENV_KERNEL}" "${ENV_THP}" "${ENV_GOVERNOR}" "${ENV_NO_TURBO}" "${ORIG_PC}" <<'PY'
import json, sys
tag, rep_s, seed_s, sha, out_file, raw, kern, thp, gov, no_turbo, pc = sys.argv[1:12]
d = json.loads(raw)
d["case_tag"] = tag
d["repeat"] = int(rep_s)
d["seed"] = int(seed_s)
d["bin_sha256"] = sha
d["group_config"] = {
    "case_tag": tag, "bin_sha256": sha, "workload": d["workload"],
    "backend": "uffd", "wait": d["wait"], "chunk_pages": d["chunk_pages"],
    "working_set_mb": d["working_set_mb"], "budget_mb": d["budget_mb"],
    "env": {"kernel": kern, "thp": thp, "governor": gov, "no_turbo": no_turbo, "page_cluster": pc},
}
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== Exp A6: Same-Trace Same-Budget (${WS_MB}MiB WS / ${BUDGET_MB}MiB Budget, N=${REPEATS}, gov=${ENV_GOVERNOR}, no_turbo=${ENV_NO_TURBO}) ==="

for wl in seq_scan block_16k rand_zipf; do
  for pc in 0 3; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_kernel_case "${wl}" "${pc}" "${rep}"
    done
  done
  for wait in blocking_poll busy_poll_pinned; do
    for cp in 1 2 4 8 16; do
      for ((rep=1; rep<=REPEATS; rep++)); do
        run_uffd_case "${wl}" "${wait}" "${cp}" "${rep}"
      done
    done
  done
done

python3 "${SCRIPT_DIR}/summarize_a6.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
