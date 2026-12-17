// Inspect the output before the port sum. End-to-end parity alone cannot
// distinguish multiplication in the edge kernel from multiplication in the sum.
#include "device_steps.cuh"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace {
constexpr int count = 259; // cover a partial block, including the phase increment across blocks

struct Window {
  ocg::DeviceLinkState states[3]{};
  int active[2]{0, 2};
  unsigned long long end[2]{count, count};
  ocg::IqSample input[count]{};
  ocg::IqSample output[2 * count]{};
  ocg::DeviceTxRing ring{};
  ocg::GpuStep steps[3]{{ocg::Scale, 0.5F}, {ocg::Rotate, 0.25F, 0.0F}, {ocg::Rotate, 0.0F, 0.01F}};
  int offsets[2]{0, 0};
  int lengths[2]{0, 3};
};

void check(cudaError_t status)
{
  if (status != cudaSuccess) {
    std::fprintf(stderr, "CUDA: %s\n", cudaGetErrorString(status));
    std::exit(1);
  }
}
} // namespace

int main()
{
  int devices = 0;
  check(cudaGetDeviceCount(&devices));
  if (devices == 0) return 77;
  Window* window = nullptr;
  check(cudaMallocManaged(&window, sizeof(Window)));
  new (window) Window{};
  window->ring = {window->input, count};
  for (auto& sample : window->input) sample = {1.0F, 0.0F};

  // Two active edges share the input. The first has no further operations.
  // The second uses its original tap index but compact step index 1.
  for (int k : window->active) {
    auto& edge = window->states[k];
    edge.has_tdl = 1;
    edge.n_taps = 1;
    edge.tap_polyphase[0][3] = 1.0F;
    edge.tap_cos_phi[0] = 1.0F;
    edge.tap_gain_amp[0] = k == 0 ? 1.0F : 0.5F;
  }
  ocg::DeviceSourceTable sources{};
  sources.rings = &window->ring;
  sources.next_slot_start = window->end;
  const ocg::DeviceEdgeSteps edges{window->steps, window->offsets, window->lengths};
  ocg::launch_apply_channel_kernel_static(window->states, sources, nullptr, edges, window->output,
                                          2, count, 23040000.0F, nullptr, window->active);
  check(cudaGetLastError());
  check(cudaDeviceSynchronize());
  bool ok = true;
  for (int i = 0; i < count; ++i) {
    const auto a = window->output[i];
    const auto b = window->output[count + i];
    const double phase = 0.25 + 0.01 * i;
    const double error = std::hypot(b.i - 0.25 * std::cos(phase), b.q - 0.25 * std::sin(phase));
    if (a.i != 1.0F || a.q != 0.0F || !(error < 1e-6)) {
      std::fprintf(stderr, "Incorrect edge contributions at sample %d: (%g,%g), (%g,%g)\n", i, a.i, a.q, b.i, b.q);
      ok = false;
      break;
    }
  }
  check(cudaFree(window));
  return ok ? 0 : 1;
}
