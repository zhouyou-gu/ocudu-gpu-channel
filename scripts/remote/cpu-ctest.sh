#!/usr/bin/env bash
# Builds the CPU-only library on the RTX workstation and runs its unit tests.
#
# The GPU sequence (gpu-test-sequence.sh) runs the same tests in the CUDA build.
# This script runs them in a build without CUDA, where the CPU backend is the
# only backend, and can run them under ThreadSanitizer.
#
# It uploads the local working tree first, so it tests uncommitted code.
#
#   scripts/remote/cpu-ctest.sh [--tsan] [ctest arguments ...]
#
#   --tsan   build with -fsanitize=thread in a separate build directory and
#            fail on any reported data race
#
# Example: scripts/remote/cpu-ctest.sh --tsan -R 'broker|control_server'
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "${script_dir}/common.sh"

mode=release
if [[ "${1:-}" == "--tsan" ]]; then
  mode=tsan
  shift
fi

upload_working_tree

remote_sh bash -s -- "${REMOTE_WORKSPACE}" "${REMOTE_PROJECT_ROOT}" "${REMOTE_BUILDS_ROOT}" "${mode}" "$@" <<'REMOTE'
set -uo pipefail

workspace="$1"
project_root="$2"
builds_root="$3"
mode="$4"
shift 4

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

fail() { echo "CPU CTEST FAILED: $1" >&2; exit 1; }

if [[ "${mode}" == tsan ]]; then
  build="${builds_root}/ocudu-gpu-channel/cpu-tsan"
  build_type=RelWithDebInfo
  flags="-fsanitize=thread"
  mkdir -p "${build}"
  # libzmq is not built with the sanitizer, so the sanitizer cannot follow the
  # lock-free queue between a caller thread and libzmq's I/O thread and reports
  # it. Reports whose stack is inside libzmq are left out; nothing else is.
  printf 'race:libzmq.so\ncalled_from_lib:libzmq.so\n' > "${build}/tsan-suppressions.txt"
  # Any other reported race fails the test that produced it.
  export TSAN_OPTIONS="halt_on_error=1 exitcode=66 second_deadlock_stack=1 suppressions=${build}/tsan-suppressions.txt"
  # ThreadSanitizer needs a fixed memory layout. With address randomisation on,
  # it stops at start with "unexpected memory mapping" on this kernel.
  run=(setarch "$(uname -m)" -R)
else
  build="${builds_root}/ocudu-gpu-channel/cpu-release"
  build_type=Release
  flags=""
  run=()
fi
mkdir -p "${build}"

echo "== CPU ${mode} build =="
cmake -S "${project_root}" -B "${build}" \
  -DCMAKE_BUILD_TYPE="${build_type}" \
  -DCMAKE_CXX_FLAGS="${flags}" \
  -DCMAKE_EXE_LINKER_FLAGS="${flags}" \
  -DOCUDU_GPU_CHANNEL_ENABLE_CUDA=OFF >/tmp/cpu-ctest-cmake.log 2>&1 \
  || { tail -25 /tmp/cpu-ctest-cmake.log; fail "cmake configure"; }
cmake --build "${build}" -j"$(nproc)" >/tmp/cpu-ctest-build.log 2>&1 \
  || { grep -E "error|Error" -A4 /tmp/cpu-ctest-build.log | head -60; tail -15 /tmp/cpu-ctest-build.log; fail "cmake build"; }
echo "    build OK"

echo "== unit tests =="
"${run[@]}" ctest --test-dir "${build}" -V "$@" >/tmp/cpu-ctest.log 2>&1 \
  || { grep -E "\*\*\*Failed|FAILED|FATAL: ThreadSanitizer|WARNING: ThreadSanitizer|SUMMARY: ThreadSanitizer|Timeout" -B30 /tmp/cpu-ctest.log | tail -120; fail "ctest"; }
grep -E "tests passed" /tmp/cpu-ctest.log | sed 's/^/    /'
grep -E "ThreadSanitizer: Matched [0-9]+ suppressions" /tmp/cpu-ctest.log | sort | uniq -c | sed 's/^/    /'
# The broker test prints a hash of the relayed stream; a change that must not
# alter the relay is checked against the value from the revision before it.
grep -oE "relay stream hash=[0-9a-f]+" /tmp/cpu-ctest.log | sed 's/^/    /'
echo "CPU CTEST PASSED (${mode})"
REMOTE
