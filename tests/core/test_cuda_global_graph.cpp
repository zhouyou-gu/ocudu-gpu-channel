#include "ocudu_gpu_channel/backend.h"
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/ring.h"

#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using namespace ocg;
constexpr std::size_t batch = 769;
constexpr std::size_t rate = 23040000;

void require(bool condition, const char* message)
{
  if (!condition) throw std::runtime_error(message);
}

struct Receiver {
  std::string id;
  SampleClock arrival[2]{};
  SampleClock delivered{};
  IqRing tx[2];
  std::vector<SuperpositionInput> inputs;
  std::vector<IqSample> output[2];
  std::span<IqSample> rows[2];
  std::uint64_t position = 0;
};

std::vector<IqSample> relay(const char* path, bool global, std::size_t limit)
{
  auto cfg = load_config_file(path);
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = batch;
  cfg.runtime.cuda_host_memory = CudaHostMemory::Copy;
  cfg.runtime.prune_threshold_db = -10;
  cfg.runtime.cuda_graph_global = global;
  if (limit) cfg.runtime.cuda_graph_window_samples = limit;
  cfg.models.at("flat").chain.front().taps.front().delay_samples = 1.5;

  Receiver receivers[2];
  ChannelStateManager state;
  state.configure_updates({.logger = [](std::string_view) {}});
  auto proc = create_channel_processor(cfg, state);
  const auto topology = resolve_topology(cfg);
  const auto* noise = find_model(cfg, "noise_floor");
  for (int n = 0; n < 2; ++n) {
    auto& r = receivers[n];
    r.id = n == 0 ? "a" : "b";
    require(proc->selects_gpu_window(r.id) == global, "wrong common length selection mode");
    for (int port = 0; port < 2; ++port) {
      auto& ring = r.tx[port];
      ring.reset(proc->tx_history_samples() + 4 * batch, batch);
      proc->register_gpu_ring(ring.storage());
      // Prefill distinct histories. Publish arrival counts separately so
      // reading past an arrival also changes the fractional delay result.
      std::vector<IqSample> samples(4 * batch);
      for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = {float((i + 7 * n) % 31) / 31, float((i + 5 * port) % 19) / 19};
      }
      require(ring.push(samples), "TX overflow");
      for (auto span : ring.stored(0, samples.size())) {
        if (!span.empty()) proc->copy_to_gpu_ring(span);
      }
    }
    std::vector<TxRingBinding> bindings;
    for (const auto& lane : topology.lanes) {
      if (lane.dst_node != r.id) continue;
      SuperpositionInput in;
      in.link_key = lane.key;
      in.model = find_model(cfg, lane.model_id);
      in.rx_port = lane.rx_port;
      in.tx_port = lane.tx_port;
      r.inputs.push_back(in);
      auto& ring = r.tx[lane.tx_port];
      bindings.push_back({ring.storage(), ring.capacity()});
    }
    proc->bind_tx_rings(r.id, bindings);
    state.set_node_clocks(r.id, {.longest_window = batch,
                                 .arrival = {&r.arrival[0], &r.arrival[1]},
                                 .delivery = {{&r.delivered, batch}},
                                 .gpu_selection = global});
  }

  // Different starting positions, unequal tails, an absent TX input, an
  // entirely idle step, and a receiver with all its edges pruned.
  constexpr std::size_t lengths[][2] = {{0, 0}, {0, 769}, {769, 1}, {258, 517},
                                        {129, 0}, {0, 258}, {513, 512}, {1, 1}};
  std::vector<IqSample> result;
  std::size_t calls = 0, shared = 0;
  for (std::size_t step = 0; step < std::size(lengths); ++step) {
    if (step == 3 || step == 5) {
      const auto reply = state.handle_update(step == 3
          ? R"({"link_id":"b>a:flat","param":"path_loss_db","value":12})"
          : R"({"link_id":"b>a:flat","param":"path_loss_db","value":6})");
      require(reply.find("\"ok\":true") != std::string::npos, "gain change rejected");
    }
    std::vector<ReceiverWindow> ready;
    for (int n = 0; n < 2; ++n) {
      auto& r = receivers[n];
      const auto length = lengths[step][n];
      r.delivered.store(r.position);
      r.arrival[n].store(r.position + length);
      r.arrival[1 - n].store(r.position + length + 7);
      auto& w = state.begin_window(r.id, r.inputs, 2);
      require(w.start == r.position && w.length == (global && length ? batch : length),
              "an unavailable source advanced a receiver");
      if (!length) continue;
      require(w.active_lanes == (n == 0 && (step == 3 || step == 4) ? 0 : 4), "wrong pruning");
      state.fold(w, r.inputs);
      for (int port = 0; port < 2; ++port) {
        r.output[port].assign(w.length, IqSample{1234, -1234});
        r.rows[port] = r.output[port];
      }
      ready.push_back({r.id, w, r.inputs, noise, rate, r.rows});
    }
    proc->process_windows(ready);
    calls += ready.size();
    shared += ready.size() == 2;
    for (auto& r : ready) {
      const int n = r.node == "a" ? 0 : 1;
      const auto length = lengths[step][n];
      require(r.window.length == length, "receivers shared a sample count");
      const auto expected = global ? (limit ? (length - 1) / limit + 1 : 1) : 0;
      require(r.window.gpu_iterations == expected, "wrong number of rounds");
      for (auto row : r.outputs) {
        for (auto sample : row.subspan(length)) {
          require(sample.i == 1234 && sample.q == -1234, "wrote past a receiver's tail");
        }
        result.insert(result.end(), row.begin(), row.begin() + length);
      }
      state.complete_window(r.window);
      receivers[n].position += length;
    }
    for (const auto& r : receivers) {
      require(state.node_clock(r.id).load() == r.position, "a blocked receiver moved");
    }
    if (global) {
      const auto stats = proc->graph_stats();
      require(stats.launches == calls - shared && stats.shared_launches == shared &&
              stats.receivers == calls, "expected one launch per nonempty set of ready nodes");
    }
  }
  proc->release_gpu_rings();
  return result;
}

} // namespace

int main(int argc, char** argv)
{
  if (argc != 2) return 1;
  const auto gpu = ocg::probe_cuda_hardware(0);
  if (!gpu.ok || gpu.runtime_version < 12040) return 77;
  try {
    const auto reference = relay(argv[1], false, 0);
    // One round, an explicit dependency graph and a conditional loop.
    for (auto limit : {0, 257, 19}) {
      const auto actual = relay(argv[1], true, limit);
      require(!actual.empty() && actual.size() == reference.size(), "output lengths differ");
      for (std::size_t i = 0; i < actual.size(); ++i) {
        if (!std::isfinite(actual[i].i) || !std::isfinite(actual[i].q) ||
            std::memcmp(&reference[i], &actual[i], sizeof(ocg::IqSample))) {
          std::cerr << "IQ mismatch at sample " << i << " with window limit " << limit << '\n';
          return 1;
        }
      }
    }
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
