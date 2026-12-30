#!/usr/bin/env bash
set -euo pipefail

# N-29: Semantic KV-Cache Quantization inside ublk (BF16 -> Q8_0 / Q4_0 / Q4_0+LZ4)
# Compares lossless baselines (ram_lz4, bf16_zstd) vs semantic quantization (kv_q8, kv_q4, kv_q4_lz4)
# on 512 MiB authentic Gaussian BF16 KV-Cache & MoE workloads (320 MiB cgroup, 4T, locked 2.3 GHz).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
UBLK_BIN="${REPO_DIR}/build/uzswap_ublk_drv"
LLM_BIN="${REPO_DIR}/build/uzswap_llm_bench"

REPEATS="${REPEATS:-3}"
RUN_ID="${RUN_ID:-ublk-kv-quant-v1}"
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
UBLK_PID=""
CUR_DEV_ID=0

stop_ublk() {
  for dev in /dev/ublkb*; do
    [[ -b "$dev" ]] && sudo swapoff "$dev" 2>/dev/null || true
  done
  if [[ -n "${UBLK_PID}" ]] || pgrep -x uzswap_ublk_drv >/dev/null 2>&1; then
    for i in $(seq 1 100); do
      if (( i == 1 || i % 10 == 0 )); then
        sudo pkill -TERM -x uzswap_ublk_drv 2>/dev/null || true
      fi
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
sudo sysctl -qw vm.page-cluster=3

start_ublk() {
  local mode="$1" dev_id="$2"
  stop_ublk
  CUR_DEV_ID="${dev_id}"
  sudo swapoff -a
  echo N | sudo tee /sys/module/zswap/parameters/enabled >/dev/null

  local ready_f="/tmp/ublk_kvq_ready_$$_${dev_id}"
  local stats_f="${OUT_DIR}/ublk_stats_${mode}.json"
  sudo rm -f "${ready_f}"
  # Use 4 queues, spin=0 (avoids stealing CPU from 4 LLM worker threads on 4C/8T!)
  sudo "${UBLK_BIN}" --mode "${mode}" --queues 4 --spin-us 0 \
    --size-mb 1024 --dev-id "${dev_id}" --ready-file "${ready_f}" --stats-file "${stats_f}" \
    >"${OUT_DIR}/ublk_${mode}.log" 2>&1 &
  UBLK_PID=$!

  for _ in $(seq 1 60); do
    [[ -f "${ready_f}" && -b "/dev/ublkb${dev_id}" ]] && break
    sleep 0.1
  done
  sudo rm -f "${ready_f}"
  sudo mkswap -q "/dev/ublkb${dev_id}"
  sudo swapon "/dev/ublkb${dev_id}"
}

run_case() {
  local prof="$1" wl="$2" lossy="$3" rep="$4"
  local seed=$((42 + rep))
  local tag="kvq__${prof}__${wl}"
  local fname="${tag}__r${rep}.json"
  echo "${fname}" >> "${MANIFEST_FILE}"
  echo "[run] ${tag}__r${rep}"
  local raw
  raw="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=320M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${LLM_BIN}" --workload "${wl}" --total-mb 512 --threads 4 --steps 16 \
    --allow-lossy "${lossy}" --seed "${seed}")"
  python3 - "${tag}" "${prof}" "${wl}" "${rep}" "${OUT_DIR}/${fname}" "${raw}" <<'PY'
import json, sys
tag, prof, wl, rep, out_file, raw = sys.argv[1:7]
d = json.loads(raw)
d["case_tag"] = tag
d["profile"] = prof
d["workload"] = wl
d["repeat"] = int(rep)
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== N-29: Semantic KV-Cache Quantization in ublk (${RUN_ID}, N=${REPEATS}, 2.3 GHz) ==="

# 0. In-RAM upper bound (no swap, 1024M cgroup)
for wl in kv_attn moe_gemv; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    tag="kvq__ram_no_swap__${wl}"
    fname="${tag}__r${rep}.json"
    echo "${fname}" >> "${MANIFEST_FILE}"
    echo "[run] ${tag}__r${rep}"
    raw="$(sudo systemd-run --quiet --wait --pipe --collect -p "MemoryMax=1024M" \
      "${LLM_BIN}" --workload "${wl}" --total-mb 512 --threads 4 --steps 16 --seed $((42 + rep)))"
    python3 - "${tag}" "ram_no_swap" "${wl}" "${rep}" "${OUT_DIR}/${fname}" "${raw}" <<'PY'
import json, sys
tag, prof, wl, rep, out_file, raw = sys.argv[1:7]
d = json.loads(raw)
d["case_tag"] = tag; d["profile"] = prof; d["workload"] = wl; d["repeat"] = int(rep)
with open(out_file, "w") as f: json.dump(d, f, indent=2)
PY
  done
done

# 1. ublk modes: lossless baselines (ram_lz4, bf16_zstd) vs semantic quantization (kv_q8, kv_q4, kv_q4_lz4)
dev_idx=0
for spec in "ram_lz4:0" "bf16_zstd:0" "kv_q8:1" "kv_q4:1" "kv_q4_lz4:1"; do
  mode="${spec%%:*}"
  lossy="${spec##*:}"
  start_ublk "${mode}" "${dev_idx}"
  dev_idx=$((dev_idx + 1))
  for wl in kv_attn moe_gemv; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_case "ublk_${mode}" "${wl}" "${lossy}" "${rep}"
    done
  done
done

stop_ublk
python3 "${SCRIPT_DIR}/summarize_kv_quant.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
