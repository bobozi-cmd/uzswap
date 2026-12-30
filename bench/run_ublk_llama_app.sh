#!/usr/bin/env bash
set -euo pipefail

# N-30: Real llama.cpp Multi-Session FP16 KV-Cache Offloading on ublk Semantic Quantization
# Compares: ram_no_swap, kernel_zswap_lz4 (HDD), ublk_ram_lz4, ublk_fp16_zstd,
#           ublk_kv_f16_q8, ublk_kv_f16_q4

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
UBLK_BIN="${REPO_DIR}/build/uzswap_ublk_drv"
KV_TIER_SO="${REPO_DIR}/build/libuzswap_kv_tier.so"
LLAMA_BIN="${LLAMA_BIN:-${HOME}/Documents/uzswap-ws/third_party/llama.cpp/build/bin/llama-server}"
MODEL_PATH="${MODEL_PATH:-${HOME}/Documents/uzswap-ws/models/qwen2.5-0.5b-instruct-q4_k_m.gguf}"

RUN_ID="${RUN_ID:-ublk-llama-app-v1}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"
PORT=18088

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"

ORIG_PC="$(sysctl -n vm.page-cluster)"
ORIG_ZSWAP="$(cat /sys/module/zswap/parameters/enabled)"
UBLK_PID=""
CUR_DEV_ID=0
LLAMA_UNIT="uzswap-llama-$$.scope"

stop_llama() {
  sudo systemctl stop "${LLAMA_UNIT}" 2>/dev/null || true
  sudo pkill -TERM -x llama-server 2>/dev/null || true
  sleep 0.5
}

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
  stop_llama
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

start_ublk_kv_dev() {
  local mode="$1" dev_id="$2"
  stop_ublk
  CUR_DEV_ID="${dev_id}"

  local ready_f="/tmp/ublk_llama_ready_$$_${dev_id}"
  local stats_f="${OUT_DIR}/ublk_stats_${mode}.json"
  sudo rm -f "${ready_f}"
  # Dedicated KV-Cache block tier (NOT global swapon!): --trust-fp16 guarantees 0% false positives!
  sudo "${UBLK_BIN}" --mode "${mode}" --queues 4 --spin-us 0 --trust-fp16 \
    --size-mb 1024 --dev-id "${dev_id}" --ready-file "${ready_f}" --stats-file "${stats_f}" \
    >"${OUT_DIR}/ublk_${mode}.log" 2>&1 &
  UBLK_PID=$!

  for _ in $(seq 1 60); do
    [[ -f "${ready_f}" && -b "/dev/ublkb${dev_id}" ]] && break
    sleep 0.1
  done
  sudo rm -f "${ready_f}"
  sudo chmod 0666 "/dev/ublkb${dev_id}"
}

run_profile() {
  local prof="$1" do_reclaim="$2" kv_dev="${3:-}"
  stop_llama
  echo "=== [llama-app] Running profile: ${prof} (reclaim=${do_reclaim}, kv_dev=${kv_dev:-none}) ==="

  local unit="uzswap-llama-${prof}-$$.scope"
  LLAMA_UNIT="${unit}"
  if [[ -n "${kv_dev}" ]]; then
    sudo systemd-run --unit="${unit}" --scope --quiet \
      -p "MemoryAccounting=yes" \
      -E "LD_PRELOAD=${KV_TIER_SO}" \
      -E "UZSWAP_KV_DEV=${kv_dev}" \
      -E "UZSWAP_KV_MIN_MB=64" \
      "${LLAMA_BIN}" -m "${MODEL_PATH}" --host 127.0.0.1 --port "${PORT}" \
      -t 4 --parallel 4 -c 32768 -ctk f16 -ctv f16 --no-warmup \
      >"${OUT_DIR}/llama_${prof}.log" 2>&1 &
  else
    sudo systemd-run --unit="${unit}" --scope --quiet \
      -p "MemoryAccounting=yes" -p "MemorySwapMax=2048M" \
      "${LLAMA_BIN}" -m "${MODEL_PATH}" --host 127.0.0.1 --port "${PORT}" \
      -t 4 --parallel 4 -c 32768 -ctk f16 -ctv f16 --no-warmup \
      >"${OUT_DIR}/llama_${prof}.log" 2>&1 &
  fi

  for _ in $(seq 1 80); do
    curl -sf "http://127.0.0.1:${PORT}/health" >/dev/null && break
    sleep 0.25
  done

  local lpid
  lpid="$(pgrep -n -x llama-server)"
  local cg_rel
  cg_rel="$(awk -F: '$1=="0"{print $3}' "/proc/${lpid}/cgroup")"
  local cg_path="/sys/fs/cgroup${cg_rel}"
  if [[ "${do_reclaim}" != "1" ]]; then
    cg_path=""
  fi

  python3 "${SCRIPT_DIR}/llama_kv_bench.py" \
    --url "http://127.0.0.1:${PORT}/completion" \
    --server-pid "${lpid}" \
    --cgroup-path "${cg_path}" \
    --evict-dev "${kv_dev}" \
    --reclaim-mb 450 \
    --filler-repeats 38 \
    --n-predict 32 \
    --profile "${prof}" \
    --out "${OUT_DIR}/llama_${prof}.json"

  stop_llama
}

# 0. In-RAM upper bound (no eviction)
run_profile "ram_no_swap" 0 ""

# 1. Linux kernel zswap (lz4) + HDD /swap.img
stop_ublk
sudo swapoff -a
sudo swapon /swap.img
echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
echo lz4 | sudo tee /sys/module/zswap/parameters/compressor >/dev/null 2>&1 || true
echo 20 | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null 2>&1 || true
run_profile "kernel_zswap_lz4" 1 ""

# 2. Dedicated ublk KV-Cache block tier (LD_PRELOAD libuzswap_kv_tier.so -> MAP_SHARED /dev/ublkbX)
dev_idx=0
for mode in "ram_lz4" "fp16_zstd" "kv_f16_q8" "kv_f16_q4"; do
  start_ublk_kv_dev "${mode}" "${dev_idx}"
  run_profile "ublk_${mode}" 0 "/dev/ublkb${dev_idx}"
  dev_idx=$((dev_idx + 1))
  stop_ublk
done

python3 "${SCRIPT_DIR}/summarize_llama_app.py" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
