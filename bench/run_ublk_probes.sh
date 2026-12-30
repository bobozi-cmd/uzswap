#!/usr/bin/env bash
set -euo pipefail

# Direction C (ublk userspace compressed swap block device) Benchmark Runner
# Runs on ub26-y7000 with locked CPU frequency (performance + no_turbo=1 @ 2.3 GHz)
# Exp C2: Isolated single-page swap-in latency via uzswap_fault_probe
# Exp C3: End-to-end seq_scan & rand_zipf via uzswap_bench (256 MiB WS / 160 MiB cgroup)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
UBLK_BIN="${REPO_DIR}/build/uzswap_ublk_drv"
FAULT_BIN="${REPO_DIR}/build/uzswap_fault_probe"
BENCH_BIN="${REPO_DIR}/build/uzswap_bench"

REPEATS="${REPEATS:-3}"
RUN_ID="${RUN_ID:-ublk-v1}"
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

stop_ublk() {
  for dev in /dev/ublkb*; do
    [[ -b "$dev" ]] && sudo swapoff "$dev" 2>/dev/null || true
  done
  if [[ -n "${UBLK_PID}" ]]; then
    sudo pkill -TERM -x uzswap_ublk_drv 2>/dev/null || true
    for _ in $(seq 1 100); do
      if ! pgrep -x uzswap_ublk_drv >/dev/null 2>&1 && [[ ! -b "/dev/ublkb${CUR_DEV_ID:-0}" && ! -c "/dev/ublkc${CUR_DEV_ID:-0}" ]]; then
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

start_ublk() {
  local mode="$1"
  local dev_id="$2"
  stop_ublk
  CUR_DEV_ID="${dev_id}"
  sudo swapoff -a
  echo N | sudo tee /sys/module/zswap/parameters/enabled >/dev/null

  local ready_f="/tmp/ublk_ready_$$_${dev_id}"
  sudo rm -f "${ready_f}"
  sudo "${UBLK_BIN}" --mode "${mode}" --size-mb 1024 --dev-id "${dev_id}" --ready-file "${ready_f}" &
  UBLK_PID=$!

  for _ in $(seq 1 50); do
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
  stop_ublk
  sudo swapon /swap.img 2>/dev/null || true
  echo lz4 | sudo tee /sys/module/zswap/parameters/compressor >/dev/null
  echo 20 | sudo tee /sys/module/zswap/parameters/max_pool_percent >/dev/null
  echo Y | sudo tee /sys/module/zswap/parameters/enabled >/dev/null
}

run_c2_fault_probe() {
  local profile="$1"
  local pc="$2"
  local rep="$3"
  local seed=$((42 + rep))
  local tag="c2__${profile}__pc${pc}"
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"

  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep}"
  local raw
  raw="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=160M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${FAULT_BIN}" --working-set-mb 256 --pattern high --samples 512 --seed "${seed}")"
  python3 - "${tag}" "${profile}" "${pc}" "${rep}" "${out_file}" "${raw}" <<'PY'
import json, sys
tag, prof, pc, rep, out_file, raw = sys.argv[1:7]
d = json.loads(raw)
d["exp"] = "c2"
d["case_tag"] = tag
d["profile"] = prof
d["page_cluster"] = int(pc)
d["repeat"] = int(rep)
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

run_c3_bench() {
  local profile="$1"
  local wl="$2"
  local pc="$3"
  local rep="$4"
  local seed=$((42 + rep))
  local tag="c3__${profile}__${wl}__pc${pc}"
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"

  sudo sysctl -qw "vm.page-cluster=${pc}"
  echo "[run] ${tag}__r${rep}"
  local raw
  raw="$(sudo systemd-run --quiet --wait --pipe --collect \
    -p "MemoryMax=160M" -p "MemorySwapMax=2048M" -p "MemoryAccounting=yes" \
    "${BENCH_BIN}" --workload "${wl}" --pattern high --threads 1 \
    --working-set-mb 256 --warmup-ops 65536 --ops 131072 --write-ratio 0.2 --seed "${seed}")"
  python3 - "${tag}" "${profile}" "${wl}" "${pc}" "${rep}" "${out_file}" "${raw}" <<'PY'
import json, sys
tag, prof, wl, pc, rep, out_file, raw = sys.argv[1:8]
d = json.loads(raw)
d["exp"] = "c3"
d["case_tag"] = tag
d["profile"] = prof
d["workload"] = wl
d["page_cluster"] = int(pc)
d["repeat"] = int(rep)
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== Direction C (ublk) Benchmarks: ${RUN_ID} (N=${REPEATS}, performance, no_turbo=1 @ 2.3 GHz) ==="

# 1. Kernel zswap_lz4 baseline
setup_kernel_zswap
for pc in 0 3; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_c2_fault_probe "kernel_zswap_lz4" "${pc}" "${rep}"
  done
  for wl in seq_rw rand_zipf; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_c3_bench "kernel_zswap_lz4" "${wl}" "${pc}" "${rep}"
    done
  done
done

# 2. ublk modes: ram_raw, ram_lz4, ram_zstd
dev_idx=0
for mode in ram_raw ram_lz4 ram_zstd; do
  start_ublk "${mode}" "${dev_idx}"
  dev_idx=$((dev_idx + 1))
  for pc in 0 3; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_c2_fault_probe "ublk_${mode}" "${pc}" "${rep}"
    done
    for wl in seq_rw rand_zipf; do
      for ((rep=1; rep<=REPEATS; rep++)); do
        run_c3_bench "ublk_${mode}" "${wl}" "${pc}" "${rep}"
      done
    done
  done
done

stop_ublk
python3 "${SCRIPT_DIR}/summarize_ublk.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
