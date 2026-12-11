#!/usr/bin/env bash
# Fan-in topology sweep: drives 21 generated configs through the bench under
# the CUDA backend and captures per-config metrics (bench latency, per-phase
# GPU µs, nvidia-smi snapshot during the run, GPU memory delta, PCIe state).
# For each config: also runs a short nsys trace for kernel-level timing.
# Output: one results directory on the remote containing JSON + raw CSVs.
# The script exits 1 when a bench run, a trace or the reading of a trace
# failed for any config.
#
# Usage: scripts/remote/perf-fanin-sweep.sh [duration_seconds]
#
# PERF_FANIN_REVISION=<git revision> sweeps that committed revision in place of
# the working tree, for a comparison with an earlier state. Its source and its
# build go to their own directories under the remote workspace
# (revisions/<hash>/), so the working tree's build is left as it is.
#
# PERF_FANIN_BENCH_ENV=NAME=VALUE[,NAME=VALUE...] sets the bench's measurement
# knobs for every run of the sweep, for example OCG_BENCH_THREADS=1,OCG_BENCH_PACE=1.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${script_dir}/common.sh"

duration_seconds="${1:-10}"

case "${REMOTE_PROJECT_ROOT}" in
  "~/"*) remote_dest="${REMOTE_PROJECT_ROOT#\~/}" ;;
  *) remote_dest="${REMOTE_PROJECT_ROOT}" ;;
esac

sweep_project_root="${REMOTE_PROJECT_ROOT}"
sweep_builds_root="${REMOTE_BUILDS_ROOT}"
if [[ -n "${PERF_FANIN_REVISION:-}" ]]; then
  revision="$(git -C "${repo_root}" rev-parse --short=12 "${PERF_FANIN_REVISION}^{commit}")"
  export_dir="$(mktemp -d)"
  trap 'rm -rf "${export_dir}"' EXIT
  git -C "${repo_root}" archive "${revision}" | tar -x -C "${export_dir}"
  sweep_project_root="${REMOTE_WORKSPACE%/}/revisions/${revision}/src"
  sweep_builds_root="${REMOTE_WORKSPACE%/}/revisions/${revision}/builds"
  echo "== syncing revision ${revision} =="
  remote_sh bash -s -- "${sweep_project_root}" <<'MKDIR'
case "$1" in "~/"*) mkdir -p "${HOME}/${1#~/}" ;; *) mkdir -p "$1" ;; esac
MKDIR
  rsync -az --delete \
    -e "ssh -i ${REMOTE_SSH_KEY} -o BatchMode=yes -o ConnectTimeout=8" \
    "${export_dir}/" "${REMOTE_USER}@${REMOTE_HOST}:${sweep_project_root#\~/}/"
else
  echo "== syncing working tree =="
  rsync -az --delete \
    --exclude-from="${script_dir}/rsync-excludes.txt" \
    -e "ssh -i ${REMOTE_SSH_KEY} -o BatchMode=yes -o ConnectTimeout=8" \
    "${repo_root}/" "${REMOTE_USER}@${REMOTE_HOST}:${remote_dest}/"
fi

remote_sh bash -s -- "${REMOTE_WORKSPACE}" "${sweep_project_root}" "${sweep_builds_root}" "${REMOTE_RESULTS_ROOT}" "${duration_seconds}" "${PERF_FANIN_BENCH_ENV:-}" <<'REMOTE'
set -uo pipefail

workspace="$1"
project_root="$2"
builds_root="$3"
results_root="$4"
duration_seconds="$5"
IFS=, read -ra bench_env <<< "${6:-}"

expand_remote_path() {
  case "$1" in
    "~") printf '%s\n' "${HOME}" ;;
    "~/"*) printf '%s/%s\n' "${HOME}" "${1#~/}" ;;
    *) printf '%s\n' "$1" ;;
  esac
}

workspace="$(expand_remote_path "${workspace}")"
project_root="$(expand_remote_path "${project_root}")"
builds_root="$(expand_remote_path "${builds_root}")"
results_root="$(expand_remote_path "${results_root}")"
cuda_build="${builds_root}/ocudu-gpu-channel/cuda-release"

# shellcheck source=/dev/null
source "${workspace}/tools/env.sh"
export PATH="${workspace}/tools/cuda-12.8.1/bin:${PATH}"

# Build the bench from the uploaded source on every run, so the sweep never
# measures a binary of another revision.
echo "== building the bench from ${project_root} =="
mkdir -p "${cuda_build}"
cmake -S "${project_root}" -B "${cuda_build}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DOCUDU_GPU_CHANNEL_ENABLE_CUDA=ON \
  -DCMAKE_CUDA_COMPILER="${workspace}/tools/cuda-12.8.1/bin/nvcc" \
  -DOCUDU_GPU_CHANNEL_CUDA_ARCHITECTURES=120 >/dev/null || exit 1
cmake --build "${cuda_build}" -j"$(nproc)" --target ocudu-gpu-channel-bench >/dev/null || exit 1

timestamp="$(date -u +%Y%m%dT%H%M%SZ)"
out_dir="${results_root}/perf-fanin/${timestamp}"
mkdir -p "${out_dir}"
yaml_dir="${out_dir}/yaml"
mkdir -p "${yaml_dir}"
echo "out_dir=${out_dir}"
echo "bench_env=${bench_env[*]}" > "${out_dir}/bench-env.txt"

# ---- Config list (mode, M, N, label) ----
# Set 1: 1-to-N for N in {1,2,4,8,16,32,64}
# Set 2 sym: M=N for M in {2,4,8,16}
# Set 2 many-N (cells few, users many): (2,4),(2,8),(2,16),(4,8),(4,16)
# Set 2 many-M (cells many, users few): (4,2),(8,2),(16,2),(8,4),(16,4)

CONFIGS=(
  "one-to-n 1 1 one-to-n_N1"
  "one-to-n 1 2 one-to-n_N2"
  "one-to-n 1 4 one-to-n_N4"
  "one-to-n 1 8 one-to-n_N8"
  "one-to-n 1 16 one-to-n_N16"
  "one-to-n 1 32 one-to-n_N32"
  "one-to-n 1 64 one-to-n_N64"
  "m-to-n 2 2 m-to-n_M2_N2"
  "m-to-n 4 4 m-to-n_M4_N4"
  "m-to-n 8 8 m-to-n_M8_N8"
  "m-to-n 16 16 m-to-n_M16_N16"
  "m-to-n 2 4 m-to-n_M2_N4"
  "m-to-n 2 8 m-to-n_M2_N8"
  "m-to-n 2 16 m-to-n_M2_N16"
  "m-to-n 4 8 m-to-n_M4_N8"
  "m-to-n 4 16 m-to-n_M4_N16"
  "m-to-n 4 2 m-to-n_M4_N2"
  "m-to-n 8 2 m-to-n_M8_N2"
  "m-to-n 16 2 m-to-n_M16_N2"
  "m-to-n 8 4 m-to-n_M8_N4"
  "m-to-n 16 4 m-to-n_M16_N4"
  # CDL-shaped measurements: TR 38.901 §7.7.2 TDL-A (23 taps + Jakes fading)
  # applied to every edge. The two-row pair compares per-edge kernel cost
  # (1-edge baseline) against an 8-UE fan-in (16 edges) under realistic
  # multipath, so the performance section can quote kernel µs under the same
  # channel any real OCUDU deployment would see -- not the 1-tap cuda_mvp.
  "static-tdl-a 1 2 tdl-a_E2"
  "static-tdl-a 8 16 tdl-a_E16"
)

# ---- Per-config: bench + nvidia-smi snapshot during ----
sweep_json="${out_dir}/sweep.json"
: > "${sweep_json}"

failures=0

# Idle baseline once
idle_mem_used="$(nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits | head -1)"
echo "idle_gpu_mem_MiB=${idle_mem_used}" > "${out_dir}/idle-baseline.txt"

for cfg in "${CONFIGS[@]}"; do
  read -r mode M N label <<< "${cfg}"
  yaml="${yaml_dir}/${label}.yaml"
  csv="${out_dir}/${label}.csv"
  gpu_snap="${out_dir}/${label}.gpu.csv"
  nsys_rep="${out_dir}/${label}.nsys-rep"

  # Generate YAML
  if [[ "${mode}" == "one-to-n" ]]; then
    python3 "${project_root}/scripts/tools/gen_topology.py" one-to-n "${N}" "${yaml}"
  elif [[ "${mode}" == "m-to-n" ]]; then
    python3 "${project_root}/scripts/tools/gen_topology.py" m-to-n "${M}" "${N}" "${yaml}"
  elif [[ "${mode}" == "static-tdl-a" ]]; then
    # Static TDL-A example -- 1-edge (M=1 -> demo YAML) or 8-edge fan-in.
    if [[ "${M}" == "1" ]]; then
      cp "${project_root}/use_cases/configs/topologies/channel_models/topology.tdl-a.cuda.yaml" "${yaml}"
    else
      cp "${project_root}/use_cases/configs/topologies/perf/topology.perf-tdl-a-fanin-8.cuda.yaml" "${yaml}"
    fi
  else
    echo "    unknown mode '${mode}' for ${label}" >&2
    continue
  fi

  echo "== [bench] ${label} =="
  # Bench in background so we can snapshot nvidia-smi mid-flight
  env "${bench_env[@]}" "${cuda_build}/ocudu-gpu-channel-bench" --config "${yaml}" --duration "${duration_seconds}s" --scs-khz 30 \
    > "${csv}" 2>"${csv}.stderr" &
  bench_pid=$!
  sleep 1.5  # warmup so PCIe link is at full speed
  nvidia-smi --query-gpu=memory.used,pcie.link.gen.current,pcie.link.width.current,utilization.gpu,utilization.memory,clocks.current.graphics,clocks.current.memory,power.draw \
    --format=csv,noheader,nounits > "${gpu_snap}"
  wait "${bench_pid}" || { echo "    bench FAILED for ${label}"; failures=$((failures + 1)); }

  # Brief nsys trace: another short bench run so we capture kernel + memcpy
  # stats. The trace covers the whole run. nsys returns the bench's exit
  # status, so the bench must end by itself: a trace shorter than the run
  # stops the bench with SIGTERM and reads as a failure (status 143).
  nsys profile --trace=cuda --stats=false \
    --output="${out_dir}/${label}-nsys" --force-overwrite=true \
    env "${bench_env[@]}" "${cuda_build}/ocudu-gpu-channel-bench" --config "${yaml}" --duration 2s --scs-khz 30 \
    > "${out_dir}/${label}.nsys.log" 2>&1 \
    || { echo "    nsys FAILED for ${label}"; failures=$((failures + 1)); }
  nsys stats --report cuda_gpu_kern_sum --report cuda_gpu_mem_time_sum --report cuda_gpu_mem_size_sum \
    "${out_dir}/${label}-nsys.nsys-rep" > "${out_dir}/${label}.nsys-stats.txt" 2>"${out_dir}/${label}.nsys-stats.err" \
    || { echo "    nsys stats FAILED for ${label}"; failures=$((failures + 1)); }

  # Aggregate one JSON line per config
  python3 - "${label}" "${mode}" "${M}" "${N}" "${csv}" "${gpu_snap}" "${out_dir}/${label}.nsys-stats.txt" "${idle_mem_used}" <<'PY' >> "${sweep_json}"
import csv, json, os, re, sys
label, mode, M, N, bench_csv, gpu_snap, nsys_stats, idle_mem_used = sys.argv[1:9]
rec = {"label": label, "mode": mode, "M": int(M), "N": int(N), "metrics": {}}

# parse bench CSV
try:
    with open(bench_csv) as fh:
        for row in csv.reader(fh):
            if len(row) >= 9 and row[0] in ("model_mix_latency","h2d_us","kernel_us","d2h_us","gpu_process_us"):
                rec["metrics"][row[0]] = {
                    "p50_us": float(row[2]), "p95_us": float(row[3]),
                    "p99_us": float(row[4]), "max_us": float(row[6]),
                    "gate": row[8],
                }
            elif row and row[0] == "backend":
                rec["backend"] = row[1]
            elif row and row[0] == "iterations":
                rec["iterations"] = int(row[1])
except Exception as e:
    rec["bench_error"] = str(e)

# parse gpu snapshot
try:
    parts = open(gpu_snap).read().strip().split(",")
    rec["gpu_snap"] = {
        "mem_used_MiB": int(parts[0].strip()),
        "mem_delta_MiB": int(parts[0].strip()) - int(idle_mem_used),
        "pcie_gen": parts[1].strip(),
        "pcie_width": parts[2].strip(),
        "util_gpu_pct": int(parts[3].strip()),
        "util_mem_pct": int(parts[4].strip()),
        "graphics_clock_MHz": int(parts[5].strip()),
        "mem_clock_MHz": int(parts[6].strip()),
        "power_W": float(parts[7].strip()),
    }
except Exception as e:
    rec["gpu_snap_error"] = str(e)

# parse nsys stats: kernel + memcpy avg/median time
try:
    text = open(nsys_stats).read()
    # cuda_gpu_kern_sum columns: Time(%) TotalTime Instances Avg Med Min Max StdDev Name
    # Avg and Med carry a decimal part.
    krow = None
    for line in text.splitlines():
        if "superpose_kernel" in line:
            krow = line.split()
            break
    if krow:
        rec["kernel_ns"] = {
            "instances": int(krow[2].replace(",","")),
            "avg_ns": float(krow[3].replace(",","")),
            "med_ns": float(krow[4].replace(",","")),
            "max_ns": float(krow[6].replace(",","")),
        }
    # parse cuda_gpu_mem_time_sum: H2D / D2H total time
    h2d_total_ns, h2d_count = None, None
    d2h_total_ns, d2h_count = None, None
    h2d_total_MB = None
    d2h_total_MB = None
    in_time = False
    in_size = False
    for line in text.splitlines():
        if "cuda_gpu_mem_time_sum" in line: in_time, in_size = True, False
        elif "cuda_gpu_mem_size_sum" in line: in_size, in_time = True, False
        if in_time and "[CUDA memcpy Host-to-Device]" in line:
            cols = line.split()
            h2d_total_ns = int(cols[1].replace(",",""))
            h2d_count = int(cols[2].replace(",",""))
        if in_time and "[CUDA memcpy Device-to-Host]" in line:
            cols = line.split()
            d2h_total_ns = int(cols[1].replace(",",""))
            d2h_count = int(cols[2].replace(",",""))
        if in_size and "[CUDA memcpy Host-to-Device]" in line:
            cols = line.split()
            h2d_total_MB = float(cols[0].replace(",",""))
        if in_size and "[CUDA memcpy Device-to-Host]" in line:
            cols = line.split()
            d2h_total_MB = float(cols[0].replace(",",""))
    if h2d_total_ns and h2d_total_MB:
        rec["pcie_h2d"] = {
            "total_ns_on_bus": h2d_total_ns,
            "count": h2d_count,
            "total_MB": h2d_total_MB,
            "sustained_GBps": h2d_total_MB / (h2d_total_ns / 1e9 * 1024),
        }
    if d2h_total_ns and d2h_total_MB:
        rec["pcie_d2h"] = {
            "total_ns_on_bus": d2h_total_ns,
            "count": d2h_count,
            "total_MB": d2h_total_MB,
            "sustained_GBps": d2h_total_MB / (d2h_total_ns / 1e9 * 1024),
        }
except Exception as e:
    rec["nsys_error"] = str(e)

print(json.dumps(rec))
PY
  rm -f "${out_dir}/${label}-nsys.sqlite"   # keep .nsys-rep, drop the giant sqlite
done

unread="$(grep -c '"nsys_error"' "${sweep_json}" || true)"
echo "== sweep done =="
echo "out_dir=${out_dir}"
echo "configs=$(wc -l < "${sweep_json}")"
echo "failed_steps=${failures} traces_not_read=${unread}"
[[ "${failures}" -eq 0 && "${unread}" -eq 0 ]]
REMOTE
