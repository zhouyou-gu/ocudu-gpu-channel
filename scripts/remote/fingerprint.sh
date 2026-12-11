#!/usr/bin/env bash
# Prints output fingerprints of the channel processor on the RTX workstation.
#
# A change that must not alter the output is checked by running this script
# before and after the change and comparing the two listings: equal lines mean
# equal output bytes. The cases cover the CPU and CUDA backends, pruning with
# and without hysteresis and noise folding, and channel updates replayed from
# tests/fingerprint/.
#
# It uploads the local working tree first, so it measures uncommitted code.
#
#   scripts/remote/fingerprint.sh > listing.txt
#   diff baseline.txt listing.txt
#
# FINGERPRINT_HOST_MEMORY=<copy|zero_copy> adds the CUDA cases once more with
# that runtime.cuda_host_memory. With copy the nodes on the GPU channel path
# read their input windows from GPU rings; with zero_copy the kernels read them
# in place. Their fingerprints must equal the CUDA ones.
#
# Progress goes to stderr; the listing goes to stdout, one line per case.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${script_dir}/common.sh"

upload_working_tree

remote_sh bash -s -- "${REMOTE_WORKSPACE}" "${REMOTE_PROJECT_ROOT}" "${REMOTE_BUILDS_ROOT}" "${FINGERPRINT_HOST_MEMORY:-}" <<'REMOTE'
set -uo pipefail

workspace="$1"
project_root="$2"
builds_root="$3"
host_memory="${4:-}"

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

if [[ ! -f "${workspace}/tools/env.sh" ]]; then
  echo "missing ${workspace}/tools/env.sh; run scripts/remote/bootstrap-user-tools.sh first" >&2
  exit 1
fi
# shellcheck source=/dev/null
source "${workspace}/tools/env.sh"

fail() { echo "FINGERPRINT FAILED: $1" >&2; exit 1; }

cpu_build="${builds_root}/ocudu-gpu-channel/cpu-release"
cuda_build="${builds_root}/ocudu-gpu-channel/cuda-release"
mkdir -p "${cpu_build}" "${cuda_build}"

echo "== CPU build ==" >&2
cmake -S "${project_root}" -B "${cpu_build}" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="" -DCMAKE_EXE_LINKER_FLAGS="" \
  -DOCUDU_GPU_CHANNEL_ENABLE_CUDA=OFF >/tmp/fp-cpu-cmake.log 2>&1 \
  || { tail -25 /tmp/fp-cpu-cmake.log >&2; fail "CPU cmake configure"; }
cmake --build "${cpu_build}" -j"$(nproc)" --target ocudu-channel-fingerprint >/tmp/fp-cpu-build.log 2>&1 \
  || { tail -40 /tmp/fp-cpu-build.log >&2; fail "CPU build"; }

echo "== CUDA build ==" >&2
cmake -S "${project_root}" -B "${cuda_build}" -DCMAKE_BUILD_TYPE=Release \
  -DOCUDU_GPU_CHANNEL_ENABLE_CUDA=ON \
  -DCMAKE_CUDA_COMPILER="${workspace}/tools/cuda-12.8.1/bin/nvcc" \
  -DOCUDU_GPU_CHANNEL_CUDA_ARCHITECTURES=120 >/tmp/fp-cuda-cmake.log 2>&1 \
  || { tail -25 /tmp/fp-cuda-cmake.log >&2; fail "CUDA cmake configure"; }
cmake --build "${cuda_build}" -j"$(nproc)" --target ocudu-channel-fingerprint >/tmp/fp-cuda-build.log 2>&1 \
  || { tail -40 /tmp/fp-cuda-build.log >&2; fail "CUDA build"; }

topologies="${project_root}/use_cases/configs/topologies"
updates="${project_root}/tests/fingerprint"
graph="${topologies}/basic/topology.graph.cuda.yaml"
mgnb="${topologies}/ocudu_docker/topology.multi-gnb.cuda.yaml"
mgnbnf="${topologies}/ocudu_docker/topology.multi-gnb.noise-floor.cuda.yaml"
tdla="${topologies}/channel_models/topology.tdl-a.cuda.yaml"
mimo="${topologies}/channel_models/topology.mimo-2x2-correlated.cuda.yaml"
oai="${topologies}/ocudu_native/topology.ocudu.oai-2x2.cuda.yaml"
matrix="${updates}/topology.matrix-2x2.yaml"

# name | topology | windows | options
cases=(
  "graph-default|${graph}|12|"
  "graph-prune|${graph}|12|prune=-10"
  "graph-fold|${graph}|12|prune=-10 fold=1"
  "graph-updates|${graph}|12|updates=${updates}/updates.graph.txt"
  "graph-updates-prune|${graph}|12|prune=-10 updates=${updates}/updates.graph.txt"
  "graph-updates-fold|${graph}|12|prune=-10 hyst=3 fold=1 updates=${updates}/updates.graph.txt"
  "mgnb-default|${mgnb}|18|"
  "mgnb-prune|${mgnb}|18|prune=-10"
  "mgnb-hyst|${mgnb}|18|prune=-10 hyst=3"
  "mgnb-updates|${mgnb}|18|updates=${updates}/updates.multi-gnb.txt"
  "mgnb-updates-prune|${mgnb}|18|prune=-10 updates=${updates}/updates.multi-gnb.txt"
  "mgnb-updates-hyst|${mgnb}|18|prune=-10 hyst=3 updates=${updates}/updates.multi-gnb.txt"
  "mgnbnf-default|${mgnbnf}|18|"
  "mgnbnf-fold|${mgnbnf}|18|prune=-10 fold=1"
  "mgnbnf-updates-fold|${mgnbnf}|18|prune=-10 hyst=3 fold=1 updates=${updates}/updates.multi-gnb.txt"
  "tdla-default|${tdla}|6|"
  "tdla-allpruned|${tdla}|6|prune=20"
  "mimo-default|${mimo}|8|"
  "mimo-updates|${mimo}|8|updates=${updates}/updates.mimo-2x2-correlated.txt"
  "mimo-updates-prune|${mimo}|8|prune=8.7 hyst=0.2 updates=${updates}/updates.mimo-2x2-correlated.txt"
  "oai-default|${oai}|8|"
  "oai-updates|${oai}|8|updates=${updates}/updates.oai-2x2.txt"
  "oai-updates-prune|${oai}|8|prune=-4 updates=${updates}/updates.oai-2x2.txt"
  "matrix-default|${matrix}|12|"
  "matrix-updates|${matrix}|12|updates=${updates}/updates.matrix-2x2.txt"
  "matrix-updates-prune|${matrix}|12|prune=-10 hyst=2 updates=${updates}/updates.matrix-2x2.txt"
  "matrix-updates-fold|${matrix}|12|prune=-10 hyst=2 fold=1 updates=${updates}/updates.matrix-2x2.txt"
)

run_case() {
  # $1 binary  $2 backend  $3 variant label  $4.. extra options
  local bin="$1" backend="$2" variant="$3"
  shift 3
  local entry name topo windows opts out
  for entry in "${cases[@]}"; do
    IFS='|' read -r name topo windows opts <<<"${entry}"
    # shellcheck disable=SC2086
    out="$("${bin}" "${topo}" "${backend}" "${windows}" ${opts} "$@" 2>/tmp/fp-case.err | grep -E '^backend=' | tr '\n' ' ')" \
      || { cat /tmp/fp-case.err >&2; fail "${name} ${backend} ${variant}"; }
    printf 'case=%s variant=%s %s\n' "${name}" "${variant}" "${out% }"
  done
}

echo "== CPU backend, CPU-only build ==" >&2
run_case "${cpu_build}/ocudu-channel-fingerprint" cpu cpu-threads-1
run_case "${cpu_build}/ocudu-channel-fingerprint" cpu cpu-threads-4 cpu_threads=4
echo "== CUDA backend ==" >&2
run_case "${cuda_build}/ocudu-channel-fingerprint" cuda prep-threads-1
run_case "${cuda_build}/ocudu-channel-fingerprint" cuda prep-threads-8 prep_threads=8
echo "== CPU backend, CUDA build ==" >&2
run_case "${cuda_build}/ocudu-channel-fingerprint" cpu cuda-build-cpu
if [[ -n "${host_memory}" ]]; then
  echo "== CUDA backend, host memory ${host_memory} ==" >&2
  run_case "${cuda_build}/ocudu-channel-fingerprint" cuda "hostmem-${host_memory}" "hostmem=${host_memory}"
fi
REMOTE
