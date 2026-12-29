#!/usr/bin/env bash
set -euo pipefail

# Runs all 5 Direction A (userfaultfd) overhead anatomy experiments (Exp A1-A5)
# inside pokey-uzswap-run (or directly inside the container when IN_CONTAINER=1).
# Protects non-empty OUT_DIR and writes manifest.txt for exact-scoped summary.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROBE_BIN="${REPO_DIR}/build/uzswap_uffd_probe"

REPEATS="${REPEATS:-5}"
A2_SAMPLES="${A2_SAMPLES:-4096}"
A3_CHUNKS="${A3_CHUNKS:-1024}"
A5_FAULTS_PER_THREAD="${A5_FAULTS_PER_THREAD:-2048}"
WORKING_SET_MB="${WORKING_SET_MB:-512}"

RUN_ID="${RUN_ID:-uffd-$(date +%Y%m%d-%H%M%S)}"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/bench/results/${RUN_ID}}"

if [[ "${RESUME:-0}" != "1" && -d "${OUT_DIR}" ]] && [[ -n "$(ls -A "${OUT_DIR}" 2>/dev/null)" ]]; then
  echo "Error: OUT_DIR '${OUT_DIR}' already exists and is not empty. Choose a new RUN_ID/OUT_DIR or set RESUME=1." >&2
  exit 1
fi
mkdir -p "${OUT_DIR}"
MANIFEST_FILE="${OUT_DIR}/manifest.txt"
: > "${MANIFEST_FILE}"

if [[ ! -x "${PROBE_BIN}" ]]; then
  echo "Error: ${PROBE_BIN} not found. Build it first." >&2
  exit 1
fi

BIN_SHA="$(sha256sum "${PROBE_BIN}" | awk '{print substr($1,1,12)}')"

run_probe() {
  local tag="$1"
  local rep="$2"
  shift 2
  local seed=$((42 + rep))
  local out_file="${OUT_DIR}/${tag}__r${rep}.json"
  echo "${out_file}" >> "${MANIFEST_FILE}"

  if [[ "${RESUME:-0}" == "1" && -s "${out_file}" ]]; then
    echo "[skip] ${tag}__r${rep}"
    return 0
  fi

  echo "[run] ${tag}__r${rep}"
  local raw_json
  raw_json="$("${PROBE_BIN}" "$@" --seed "${seed}")"
  python3 - "${tag}" "${rep}" "${BIN_SHA}" "${out_file}" "${raw_json}" <<'PY'
import json, sys
tag, rep_s, sha, out_file, raw = sys.argv[1:6]
d = json.loads(raw)
d["case_tag"] = tag
d["repeat"] = int(rep_s)
d["bin_sha256"] = sha
with open(out_file, "w") as f:
    json.dump(d, f, indent=2)
PY
}

echo "=== uzswap Direction A (uffd) Overhead Anatomy: ${RUN_ID} (repeats=${REPEATS}, bin=${BIN_SHA}) ==="

# Exp A1: Registration & Resident Hot-Path Tax
for ((rep=1; rep<=REPEATS; rep++)); do
  run_probe "a1__ws${WORKING_SET_MB}" "${rep}" --exp a1 --working-set-mb "${WORKING_SET_MB}"
done

# Exp A2: Single-Page Fault 4-Stage Breakdown
for mode in zeropage copy move; do
  for wait in blocking_poll hybrid_spin busy_poll_pinned; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a2__${mode}__${wait}" "${rep}" --exp a2 --mode "${mode}" --wait "${wait}" --samples "${A2_SAMPLES}"
    done
  done
done
for mode in sigbus_copy sigbus_move; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_probe "a2__${mode}__sigbus_inline" "${rep}" --exp a2 --mode "${mode}" --samples "${A2_SAMPLES}"
  done
done

# Exp A3: Multi-Page Chunk Batch Recovery & LZ4 Inflection Point
for mode in copy move; do
  for with_lz4 in 0 1; do
    for cp in 1 2 4 8 16; do
      for ((rep=1; rep<=REPEATS; rep++)); do
        run_probe "a3__${mode}__lz4_${with_lz4}__cp${cp}" "${rep}" \
          --exp a3 --mode "${mode}" --wait busy_poll_pinned --with-lz4 "${with_lz4}" \
          --chunk-pages "${cp}" --samples "${A3_CHUNKS}"
      done
    done
  done
done

# Exp A4: madvise(MADV_DONTNEED) TLB Shootdown & PAGEMAP_SCAN WP_ASYNC Tax
for threads in 1 4 8; do
  for bp in 1 4 16 64 256; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a4__t${threads}__bp${bp}__d50" "${rep}" \
        --exp a4 --threads "${threads}" --batch-pages "${bp}" \
        --working-set-mb "${WORKING_SET_MB}" --dirty-pct 50
    done
  done
done
for dp in 10 100; do
  for ((rep=1; rep<=REPEATS; rep++)); do
    run_probe "a4__t1__bp64__d${dp}" "${rep}" \
      --exp a4 --threads 1 --batch-pages 64 \
      --working-set-mb "${WORKING_SET_MB}" --dirty-pct "${dp}"
  done
done

# Exp A5: Multi-Threaded Concurrent Fault Scaling across 4 Topologies
for topo in single_fd_1h single_fd_nh sharded_fd sigbus; do
  for threads in 1 2 4 8; do
    for ((rep=1; rep<=REPEATS; rep++)); do
      run_probe "a5__${topo}__move__t${threads}" "${rep}" \
        --exp a5 --topology "${topo}" --mode move --threads "${threads}" \
        --samples "${A5_FAULTS_PER_THREAD}"
    done
  done
done

python3 "${SCRIPT_DIR}/summarize_uffd.py" --manifest "${MANIFEST_FILE}" "${OUT_DIR}" | tee "${OUT_DIR}/summary.md"
echo "=== Done. Summary saved to ${OUT_DIR}/summary.md ==="
