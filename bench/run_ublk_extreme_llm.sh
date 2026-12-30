#!/usr/bin/env bash
set -euo pipefail

# Direction C Extreme (ublk v2: 4-queue + spin + BF16 shuffle) & LLM Offloading Runner
# Suite 1: ublk v2 4Q engineering limit (single-page fault_probe + 4T seq_rw / mt_zipf)
# Suite 2: Realistic BF16 LLM Inference (kv_attn & moe_gemv, 512 MiB in 320 MiB cgroup, 4T)
#          comparing kernel zswap_lz4 (pool=20% & 50%) vs ublk v2 (ram_lz4, bf16_lz4, bf16_zstd)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
UBLK_BIN="${REPO_DIR}/build/uzswap_ublk_drv"
FAULT_BIN="${REPO_DIR}/build/uzswap_fault_probe"
BENCH_BIN="${REPO_DIR}/build/uzswap_bench"
LLM_BIN="${REPO_DIR}/build/uzswap_llm_bench"

REPEATS="${REPEATS:-3}"
RUN_ID="${RUN_ID:-ublk-llm-v1}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"
: > "${MANIFEST_FILE}"

ORIG_PC="$(sysctl -n vm.page-cluster)"
ORIG_ZSWAP="$(cat /sys/module/zswap/parameters/enabled)"
ORIG_POOL_PCT="$(cat /sys/module/zswap/parameters/max_pool_percent)"
UBLK_PID=""
CUR_DEV_ID=0

stop_ublk() {
  for dev in /dev/ublkb*; do
    [[ -b "$dev" ]] && sudo swapoff "$dev" 2>/dev/null || true
  done
  if [[ -n "${UBLK_PID}" ]]; then
    sudo pkill -TERM -x uzswap_ublk_drv 2>/dev/null || true
    for _ in $(seq 1 100); do
      if ! pgrep -x uzswap_ublk_drv >/dev/null 2>&1 && [[ ! -b "/dev/ublkb${CUR_DEV_ID}" && ! -c "/dev/ublkc${CUR_DEV_ID}" ]]; then
        break
      fi
      sleep 0.1
    done
    UBLK_PID=""
  fi
}

restore_env() {
  stop_ublk
  sudo swapon /swap.img 2>/dev/null || true
  echo "${ORIG_POOL_PCT}" | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null 2>&1 || true
  echo "${ORIG_ZSWAP}" | sudo tee /sys/module/zswap/parameters/enabled >/dev/null 2>&1 || true
  sudo sysctl -qw "vm.page-cluster=${ORIG_PC}" 2>/dev/null || true
  for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo powersave | sudo tee "$g" >/dev/null 2>&1 || true
  done
  echo 0 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null 2>&1 || true
}
trap restore_env EXIT

sudo modprobe ublk_drv
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
  echo performance | sudo tee "$g" >/dev/null
done
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null

read_vmstat() {
  awk '/^(zswpin|zswpout|pswpin|pswpout) / {print $1"="$2}' /proc/vmstat
}

start_ublk() {
  local mode="$1"
  local queues="$2"
  local spin_us="$3"
  local dev_id="$4"
  stop_ublk
  CUR_DEV_ID="${dev_id}"
  sudo swapoff -a
  echo N | sudo tee /sys/module/zswap/parameters/enabled >/dev/null

  local ready_f="/tmp/ublk_llm_ready_$$_${dev_id}"
  local stats_f="${OUT_DIR}/ublk_stats_${mode}_q${queues}_s${spin_us}.json"
  sudo rm -f "${ready_f}"
  sudo "${UBLK_BIN}" --mode "${mode}" --queues "${queues}" --spin-us "${spin_us}" \
    --size-mb 1024 --dev-id "${dev_id}" --ready-file "${ready_f}" --stats-file "${stats_f}" &
  UBLK_PID=$!

  for _ in $(seq 1 60); do
    [[ -f "${ready_f}" && -b "/dev/ublkb${dev_id}" ]] && break
    sleep 0.1
  done
  sudo rm -f "${ready_f}"
  if [[ ! -b "/dev/ublkb${dev_id}" ]]; then
    echo "Error: /dev/ublkb${dev_id} did not appear" >&2
    exit 1
  fi
  sudo mkswap -q "/dev/ublkb${dev_id}"
  sudo swapon "/dev/ublkb${dev_id}"
}

setup_kernel_zswap() {
  local pool_pct="$1"
  stop_ublk
  sudo swapon /swap.img 2>/dev/null || true
  echo lz4 | sudo tee /sys/module/zswap/parameters/compressor >/dev/null
  echo "${pool_pct}" | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null
  echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
}

wrap_and_save() {
  local suite="$1" tag="$2" prof="$3" wl="$4" pc="$5" rep="$6" out_file="$7" raw="$8" vm_b="$9" vm_a="${10}"
  python3 - "${suite}" "${tag}" "${prof}" "${wl}" "${pc}" "${rep}" "${out_file}" "${raw}" "${vm_b}" "${vm_a}" <<'PY'
import json, sys
suite, tag, prof, wl, pc, rep, out_file, raw, vm_b, vm_a = sys.argv[1:11]
def pv(s):
    return {k: int(v) for line in s.splitlines() if "=" in line for k, v in [line.split("=", 1)]}
b, a = pv(vm_b), pv(vm_a)
d = json.loads(raw)
d["suite"] = suite
d["case_tag"] = tag
d["profile"] = prof
d["workload"] = wl
d["page_cluster"] = int(pc)
d["repeat"] = int(rep)
d["vmstat_delta"] = {k: a.get(k, 0) - b.get(k, 0) for k in set(a) | set(b)}
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

run_mt_bench() {
  local prof="$1" wl="$2" pc="$3" rep="$4"
  local seed=$((42 + rep))
  local tag="s1__${prof}__${wl}__pc${pc}"
  local fname="${tag}__r${rep}.json"
  echo "${fname}" >> "${MANIFEST_FILE}"
  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep}"
  local vm_b vm_a raw
  vm_b="$(read_vmstat)"
  raw="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=160M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${BENCH_BIN}" --workload "${wl}" --pattern high --threads 4 \
    --working-set-mb 256 --warmup-ops 65536 --ops 131072 --write-ratio 0.2 --seed "${seed}")"
  vm_a="$(read_vmstat)"
  wrap_and_save "s1_mt" "${tag}" "${prof}" "${wl}" "${pc}" "${rep}" "${OUT_DIR}/${fname}" "${raw}" "${vm_b}" "${vm_a}"
}

run_fault_probe() {
  local prof="$1" pc="$2" rep="$3"
  local seed=$((42 + rep))
  local tag="s1f__${prof}__pc${pc}"
  local fname="${tag}__r${rep}.json"
  echo "${fname}" >> "${MANIFEST_FILE}"
  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep}"
  local vm_b vm_a raw
  vm_b="$(read_vmstat)"
  raw="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=160M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${FAULT_BIN}" --working-set-mb 256 --pattern high --samples 512 --seed "${seed}")"
  vm_a="$(read_vmstat)"
  wrap_and_save "s1_fault" "${tag}" "${prof}" "fault_probe" "${pc}" "${rep}" "${OUT_DIR}/${fname}" "${raw}" "${vm_b}" "${vm_a}"
}

run_llm() {
  local prof="$1" wl="$2" pc="$3" rep="$4" steps="${5:-16}"
  local seed=$((42 + rep))
  local tag="s2__${prof}__${wl}__pc${pc}"
  local fname="${tag}__r${rep}.json"
  echo "${fname}" >> "${MANIFEST_FILE}"
  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep} (steps=${steps})"
  local vm_b vm_a raw
  vm_b="$(read_vmstat)"
  raw="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=320M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${LLM_BIN}" --workload "${wl}" --total-mb 512 --threads 4 --steps "${steps}" --seed "${seed}")"
  vm_a="$(read_vmstat)"
  wrap_and_save "s2_llm" "${tag}" "${prof}" "${wl}" "${pc}" "${rep}" "${OUT_DIR}/${fname}" "${raw}" "${vm_b}" "${vm_a}"
}

echo "=== Direction C Extreme (ublk v2 4Q+Spin) & LLM BF16 Offloading: ${RUN_ID} (N=${REPEATS}, 2.3 GHz) ==="

# 1. Kernel zswap_lz4 (default 20% pool, pc=3)
setup_kernel_zswap 20
for ((rep=1; rep<=REPEATS; rep++)); do
  run_fault_probe "kernel_zswap_p20" 3 "${rep}"
  run_mt_bench "kernel_zswap_p20" "seq_rw" 3 "${rep}"
  run_mt_bench "kernel_zswap_p20" "seq_rw" 5 "${rep}"
  run_mt_bench "kernel_zswap_p20" "mt_zipf" 3 "${rep}"
done
# Note: kernel zswap gets 1.00x on BF16 and spills to HDD /swap.img (~20s/step),
# so run 2 steps x 1 repeat to capture exact spill rate & tokens/sec without 40min HDD thrash.
run_llm "kernel_zswap_p20" "kv_attn" 3 1 2
run_llm "kernel_zswap_p20" "moe_gemv" 3 1 2

# 2. Kernel zswap_lz4 (generous 50% pool, pc=3)
setup_kernel_zswap 50
run_llm "kernel_zswap_p50" "kv_attn" 3 1 2
run_llm "kernel_zswap_p50" "moe_gemv" 3 1 2

# 3. ublk v2: 4Q + spin=50us + ram_lz4 (pure engineering limit vs kernel)
start_ublk "ram_lz4" 4 50 0
for ((rep=1; rep<=REPEATS; rep++)); do
  run_fault_probe "ublk_4q_spin_lz4" 3 "${rep}"
  run_mt_bench "ublk_4q_spin_lz4" "seq_rw" 3 "${rep}"
  run_mt_bench "ublk_4q_spin_lz4" "seq_rw" 5 "${rep}"
  run_mt_bench "ublk_4q_spin_lz4" "mt_zipf" 3 "${rep}"
  run_llm "ublk_4q_raw_lz4" "kv_attn" 3 "${rep}" 16
  run_llm "ublk_4q_raw_lz4" "moe_gemv" 3 "${rep}" 16
done

# 4. ublk v2: 4Q + spin=50us + bf16_lz4 (100% lossless BF16 plane shuffle + LZ4!)
start_ublk "bf16_lz4" 4 50 1
for ((rep=1; rep<=REPEATS; rep++)); do
  run_llm "ublk_4q_bf16_lz4" "kv_attn" 3 "${rep}" 16
  run_llm "ublk_4q_bf16_lz4" "moe_gemv" 3 "${rep}" 16
done

# 5. ublk v2: 4Q + spin=50us + bf16_zstd (100% lossless BF16 plane shuffle + Zstd-1!)
start_ublk "bf16_zstd" 4 50 2
for ((rep=1; rep<=REPEATS; rep++)); do
  run_llm "ublk_4q_bf16_zstd" "kv_attn" 3 "${rep}" 16
  run_llm "ublk_4q_bf16_zstd" "moe_gemv" 3 "${rep}" 16
done

stop_ublk
python3 "${SCRIPT_DIR}/summarize_ublk_extreme.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
