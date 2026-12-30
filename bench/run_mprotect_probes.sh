#!/usr/bin/env bash
set -euo pipefail

# Direction B (mprotect + SIGSEGV) Overhead & Scaling Runner (Exp B1-B4)
# Runs on ub26-y7000 with locked CPU frequency (performance + no_turbo=1 @ 2.3 GHz)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BIN="${BIN:-${REPO_DIR}/build/uzswap_mprotect_probe}"

REPEATS="${REPEATS:-3}"
RUN_ID="${RUN_ID:-mprotect-v1}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"
: > "${MANIFEST_FILE}"

restore_cpu() {
  for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo powersave | sudo tee "$g" >/dev/null 2>&1 || true
  done
  echo 0 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null 2>&1 || true
}
trap restore_cpu EXIT

for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
  echo performance | sudo tee "$g" >/dev/null
done
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo >/dev/null

run_case() {
  local tag="$1"
  local rep="$2"
  shift 2
  local seed=$((42 + rep))
  local fname="${tag}__r${rep}.json"
  local out_file="${OUT_DIR}/${fname}"
  echo "${fname}" >> "${MANIFEST_FILE}"
  echo "[run] ${tag}__r${rep}"
  local raw
  raw="$("${BIN}" "$@" --seed "${seed}")"
  python3 - "${tag}" "${rep}" "${out_file}" "${raw}" <<'PY'
import json, sys
tag, rep, out_file, raw = sys.argv[1:5]
d = json.loads(raw)
d["case_tag"] = tag
d["repeat"] = int(rep)
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== Direction B (mprotect + SIGSEGV) Probes: ${RUN_ID} (N=${REPEATS}, performance, no_turbo=1) ==="

# Exp B1: Single-page SIGSEGV + mprotect breakdown
for mode in memcpy lz4; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "b1__${mode}" "${rep}" --exp b1 --mode "${mode}" --samples 4096
  done
done

# Exp B2: VMA splitting wall (1 .. 25,000 VMAs)
for vmas in 1 1000 5000 15000 25000; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "b2__vma${vmas}" "${rep}" --exp b2 --target-vmas "${vmas}"
  done
done

# Exp B3: Multi-threaded mmap_write_lock contention (1, 2, 4, 8T)
for t in 1 2 4 8; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "b3__t${t}" "${rep}" --exp b3 --threads "${t}" --samples 4096
  done
done

# Exp B4: Fixed-64MiB multi-page chunk + LZ4 recovery
for cp in 1 2 4 8 16; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_case "b4__cp${cp}" "${rep}" --exp b4 --chunk-pages "${cp}" --total-mb 64
  done
done

python3 "${SCRIPT_DIR}/summarize_mprotect.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
