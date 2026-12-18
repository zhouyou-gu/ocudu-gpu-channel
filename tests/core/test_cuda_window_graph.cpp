#include "ocudu_gpu_channel/backend.h"
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/ring.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using namespace ocg;

void require(bool condition, const char* message)
{
  if (!condition) throw std::runtime_error(message);
}

// Feed two TX rings independently. The stream backend uses the CPU-selected
// length as a reference for both the common sample range and the actual IQ.
std::vector<IqSample> relay(const char* path, bool graph, bool device_launch = false, bool fold = false)
{
  constexpr std::size_t batch = 769;
  constexpr std::size_t limit = 257;
  auto cfg = load_config_file(path);
  cfg.runtime.batch_samples_auto = false;
  cfg.runtime.batch_samples = batch;
  cfg.runtime.cuda_host_memory = CudaHostMemory::Copy;
  cfg.runtime.prune_threshold_db = -10;
  cfg.runtime.prune_fold_to_awgn = fold;
  cfg.runtime.cuda_launcher = device_launch ? CudaLauncher::Gpu : CudaLauncher::Cpu;
  if (graph) cfg.runtime.cuda_graph_window_samples = limit;
  // The fractional delay reads across internal graph boundaries.
  auto& tap_model = cfg.models.at("flat").chain.front();
  tap_model.taps.front().delay_samples = 0.5;
  // Odd window lengths split warps. The same absolute indices must produce
  // identical fading values with and without graph subdivision.
  tap_model.fading_enabled = true;
  tap_model.fading_f_d_max_hz = 7337.0;

  constexpr double mean_power[] = {0.25, 1.5};
  if (fold) {
    for (auto& device : cfg.devices) {
      device.tx_mean_power = mean_power[device.id == "b_p1" ? 1 : 0];
    }
    ModelStep snr;
    snr.type = ModelStepType::Awgn;
    snr.params["snr_db"] = 15;
    cfg.models.at("flat").chain.push_back(snr);
  }

  IqRing rings[2];
  SampleClock arrival[2]{}, delivery[2]{};
  ChannelStateManager state;
  state.configure_updates({.logger = [](std::string_view) {}});
  auto proc = create_channel_processor(cfg, state);
  require(proc->reads_gpu_ring("a") && proc->selects_gpu_window("a") == (graph || device_launch),
          "unexpected GPU window selection");
  auto* selector = proc->window_selector("a");
  require(bool(selector) == device_launch, "device launcher does not own window selection");
  const auto history = proc->tx_history_samples();
  for (auto& ring : rings) {
    ring.reset(history + batch * 2 + 17, batch);
    proc->register_gpu_ring(ring.storage());
  }
  std::vector<SuperpositionInput> inputs;
  std::vector<TxRingBinding> bindings;
  for (const auto& lane : resolve_topology(cfg).lanes) {
    if (lane.dst_node != "a") continue;
    SuperpositionInput input;
    input.link_key = lane.key;
    input.model = find_model(cfg, lane.model_id);
    input.rx_port = lane.rx_port;
    input.tx_port = lane.tx_port;
    inputs.push_back(input);
    auto& ring = rings[lane.tx_port];
    bindings.push_back({ring.storage(), ring.capacity()});
  }
  require(inputs.size() == 4, "expected two inputs for each of two RX ports");
  proc->bind_tx_rings("a", bindings);
  state.set_node_clocks("a", {.longest_window = batch,
                              .arrival = {&arrival[0], &arrival[1]},
                              .delivery = {{&delivery[0], batch}, {&delivery[1], batch}},
                              .gpu_selection = graph || device_launch, .launcher = selector});
  const auto* noise = find_model(cfg, "noise_floor");
  std::vector<IqSample> result;
  std::uint64_t start = 0;
  const auto supply = [&](int port, std::uint64_t end) {
    auto& ring = rings[port];
    ring.discard_before(start > history ? start - history : 0);
    const auto first = ring.next_sequence();
    require(end >= first, "invalid arrival schedule");
    std::vector<IqSample> samples;
    for (auto i = first; i < end; ++i) {
      samples.push_back({float((i + 3 * port) % 29) / 29, float((i + 2 * port) % 17) / 17});
    }
    if (!samples.empty()) {
      require(ring.push(samples), "TX ring overflow");
      for (auto span : ring.stored(first, samples.size())) {
        if (!span.empty()) proc->copy_to_gpu_ring(span);
      }
    }
    arrival[port].store(end);
  };

  std::size_t windows = 0, changed = 0;
  std::size_t last_limit = batch;
  std::size_t last_active = 4;
  for (unsigned pass = 0; pass < (fold ? 9u : 6u); ++pass) {
    const std::size_t active = pass < 6 ? (pass % 2 ? 0 : 4) : (pass == 8 ? 4 : 2);
    auto update = std::string(pass % 2
        ? R"({"link_id":"b>a:flat","param":"path_loss_db","value":12})"
        : R"({"link_id":"b>a:flat","param":"path_loss_db","value":6})");
    if (pass >= 6) {
      // At 12 dB path loss, prune TX 0 at both ports, then both inputs
      // at RX 1 without changing the active count. Finally restore all.
      update = R"({"type":"matrix_profile_swap","link_id":"b>a:flat","nt":2,"nr":2,"lanes":[)";
      for (const auto& input : inputs) {
        const bool omit = pass == 6 ? input.tx_port == 0 : pass == 7 && input.rx_port == 1;
        update += R"({"rx_port":)" + std::to_string(input.rx_port) +
                  R"(,"tx_port":)" + std::to_string(input.tx_port) +
                  R"(,"taps":[{"delay_samples":0.5,"gain_db":)" + (omit ? "0" : "6") +
                  R"(,"phase_rad":0}]},)";
      }
      update.pop_back();
      update += "]}";
    }
    const auto reply = state.handle_update(update);
    require(reply.find("\"ok\":true") != std::string::npos, "channel update rejected");
    // Exercise stable windows, same-grid length changes, grid changes,
    // and pruning or reactivation without a length change.
    for (std::size_t length : {769, 769, 1, 33, 63, 64, 65, 257, 258, 550, 769, 769}) {
      if (pass == 0 && windows == 1) {
        // A gain change alters IQ data but keeps all four edges active.
        const auto gain = state.handle_update(R"({"link_id":"b>a:flat","param":"path_loss_db","value":8,"take_effect_at_slot":2})");
        require(gain.find("\"ok\":true") != std::string::npos, "gain update rejected");
      }
      // The preceding full batch has used all the room on the second port.
      if (!device_launch && start == delivery[1].load() + batch) {
        auto& blocked = state.begin_window("a", inputs, 2);
        require(!blocked.length && blocked.waits_for_delivery, "full RX port did not block");
      }
      delivery[0].store(start);
      const bool limited = length == 550 && start >= batch;
      // Both sources supply 551 samples in this case. Only the GPU limit
      // selects 550. Leave one slot of RX credit to detect any host clipping.
      delivery[1].store(limited ? start - batch + (device_launch ? 1 : length) : start);
      if (device_launch) state.set_window_limit("a", limited ? length : batch);
      const int first = pass % 2;
      supply(first, start + length + 1);
      if (arrival[1 - first].load() == start) {
        auto& blocked = state.begin_window("a", inputs, 2);
        require(!blocked.length && !blocked.waits_for_delivery && state.node_clock("a").load() == start,
                "an absent input advanced the window");
      }
      supply(1 - first, start + length + (limited ? 1 : 0));
      auto& w = state.begin_window("a", inputs, 2);
      require(w.start == start && w.length == ((graph || device_launch) && !limited ? batch : length),
              "wrong output reservation");
      require(w.active_lanes == active, "wrong active edge set");
      if (windows == 1 || windows == 2) {
        require(w.links.front().outcome.values_changed == (windows == 2),
                "a pending update crossed its target window boundary");
      }
      require(w.available.size() == (graph || device_launch ? 2 : 0), "expected one count per TX port");
      if (graph || device_launch) {
        require(w.available[first] == length + 1 && w.available[1 - first] == length + limited,
                "wrong TX availability snapshot");
      }
      // No host IQ spans or device results exist when the manager folds the
      // new gains, even for the first window of a changed active edge set.
      double expected_power[2]{};
      for (std::size_t k = 0; fold && k < inputs.size(); ++k) {
        const auto& lane = w.lanes[k];
        if (lane.active) continue;
        expected_power[inputs[k].rx_port] += mean_power[inputs[k].tx_port] *
                                            lane.state->link->lane_gain[lane.state->lane_index];
      }
      for (int r = 0; r < 2; ++r) {
        require(std::abs(w.extra_noise_by_row[r] - expected_power[r]) < 1e-14,
                "the manager did not apply the current gains before dispatch");
      }
      const auto reservation = w.length;
      const IqSample guard{1234, -1234};
      std::vector<IqSample> output[2];
      for (auto& row : output) row.assign(w.length, guard);
      std::span<IqSample> rows[] = {output[0], output[1]};
      const auto before = proc->launcher_stats("a");
      if (device_launch && !active && last_active) {
        auto relative = *noise;
        relative.chain.front().params = {{"snr_db", 15.0}};
        bool rejected = false;
        try {
          proc->process_window("a", w, inputs, fold ? nullptr : &relative, 23040000, rows);
        } catch (const std::exception& e) {
          rejected = std::string(e.what()).find("noise_power") != std::string::npos;
        }
        require(rejected && proc->launcher_stats("a").completed_windows == before.completed_windows,
                fold ? "indexed folding ran without a receiver noise step"
                     : "CUDA silently accepted an SNR-only receiver without a power reference");
      }
      proc->process_window("a", w, inputs, noise, 23040000, rows);
      ++windows;
      for (int r = 0; r < 2; ++r) {
        const double floor = noise->chain.front().params.at("noise_power");
        require(std::abs(w.port_noise_by_row.at(r) - (floor + expected_power[r])) < 1e-14,
                "incorrect port power after the receiver launch");
      }
      // Availability changes alone leave the launch arguments unchanged.
      if (device_launch) {
        const auto after = proc->launcher_stats("a");
        if (windows == 1 || last_limit != reservation || last_active != active) ++changed;
        require(after.updated_windows == changed, "unexpected launch update on a stable window");
        if (windows > 1 && last_limit == reservation && last_active == active) {
          require(after.kernel_edits == before.kernel_edits, "GPU-selected count changed host arguments");
        }
      }
      last_limit = reservation;
      last_active = active;
      require(w.length == length, "wrong common sample count");
      const auto expected = graph ? (length + limit - 1) / limit : 0;
      require(w.gpu_iterations == (device_launch ? 1 : expected) && proc->last_timings().cuda_graph_iterations == expected,
              "unexpected number of graph iterations");
      for (const auto& row : output) {
        for (std::size_t i = length; i < row.size(); ++i) {
          require(row[i].i == guard.i && row[i].q == guard.q, "wrote beyond completed samples");
        }
        result.insert(result.end(), row.begin(), row.begin() + length);
      }
      state.complete_window(w);
      start += length;
      require(state.node_clock("a").load() == start, "wrong sample clock after publication");
    }
  }
  require(start > rings[0].capacity(), "test did not wrap the TX rings");
  const auto stats = proc->launcher_stats("a");
  require(stats.host_starts == (device_launch ? 1 : 0) &&
          stats.completed_windows == (device_launch ? windows : 0), "unexpected per-receiver launcher progress");
  if (device_launch) {
    require(stats.selected_windows == windows && stats.empty_selections == 0,
            "indexed window required a separate selection request");
  }
  proc->release_gpu_rings();
  return result;
}

} // namespace

int main(int argc, char** argv)
{
  if (argc != 2 && (argc != 3 || std::string(argv[2]) != "launcher")) return 1;
  const auto gpu = ocg::probe_cuda_hardware(0);
  if (!gpu.ok || gpu.runtime_version < (argc == 3 ? 12080 : 12040)) return 77;
  try {
    const bool device_launch = argc == 3 && std::string(argv[2]) == "launcher";
    if (device_launch) {
      const auto fixed = relay(argv[1], false, false, false);
      const auto indexed = relay(argv[1], false, true, false);
      require(fixed.size() == indexed.size() &&
              std::memcmp(fixed.data(), indexed.data(), fixed.size() * sizeof(ocg::IqSample)) == 0,
              "fixed receiver noise changed with GPU window selection");
    }
    const auto reference = relay(argv[1], false, false, device_launch);
    const auto graph = relay(argv[1], !device_launch, device_launch, device_launch);
    require(reference.size() == graph.size() && !graph.empty(), "output lengths differ");
    for (std::size_t i = 0; i < graph.size(); ++i) {
      if (!std::isfinite(graph[i].i) || !std::isfinite(graph[i].q) ||
          std::memcmp(&reference[i], &graph[i], sizeof(ocg::IqSample))) {
        std::cerr << "IQ mismatch at sample " << i << std::hexfloat
                  << ": " << reference[i].i << "," << reference[i].q << " vs "
                  << graph[i].i << "," << graph[i].q << '\n';
        return 1;
      }
    }
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
