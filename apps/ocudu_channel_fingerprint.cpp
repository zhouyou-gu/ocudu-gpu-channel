// Prints a fingerprint of the processor's output for one topology.
//
// The tool drives a topology through the channel processor the way the broker
// does: one call per radio node per window, with every lane of the node fed
// from its TX port's stream. Input samples come from a fixed pseudo-random
// sequence per TX port, so the same build prints the same fingerprint on every
// run. Two builds that print the same fingerprint produced the same output
// bytes, which is the check a behaviour-preserving change has to pass.
//
//   ocudu-channel-fingerprint <topology.yaml> <cpu|cuda> <windows> [key=value ...]
//     prune=<dB>        runtime.prune_threshold_db
//     fold=1            runtime.prune_fold_to_awgn
//     prep_threads=<n>  runtime.cuda_prep_threads
//     cpu_threads=<n>   runtime.cpu_threads
//     batch=<samples>   runtime.batch_samples
//     hostmem=<mode>    runtime.cuda_host_memory
//     launcher=cpu|gpu  launcher of the per-receiver CUDA kernel sequence
//     graph_global=1    one CUDA graph for all ready nodes
//     graph_window=<n>  CUDA graph window limit (0 selects the batch size)
//     updates=<file>    channel updates, one per line: "<window> <JSON request>".
//                       Each request is handed to the channel state manager
//                       before the first call of that window. Lines starting with # are
//                       skipped.
//     dump=<file>       also write the raw output samples
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/processing.h"
#include "ocudu_gpu_channel/ring.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace ocg;

namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

std::uint64_t fnv(const void* data, std::size_t n, std::uint64_t h)
{
  const auto* p = static_cast<const unsigned char*>(data);
  for (std::size_t i = 0; i != n; ++i) {
    h ^= p[i];
    h *= kFnvPrime;
  }
  return h;
}

void fill(std::vector<IqSample>& buf, std::uint64_t seed)
{
  std::uint64_t x = seed * 0x9E3779B97F4A7C15ULL + 0x1234567ULL;
  const auto next = [&x] {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return static_cast<float>(static_cast<std::int32_t>(x & 0xFFFFFF) - 0x800000) / 8388608.0F;
  };
  for (auto& s : buf) {
    s.i = next();
    s.q = next();
  }
}

int run(int argc, char** argv)
{
  if (argc < 4) {
    std::fprintf(stderr,
                 "usage: ocudu-channel-fingerprint <topology.yaml> <cpu|cuda> <windows> [key=value ...]\n");
    return 2;
  }
  const int windows = std::atoi(argv[3]);
  TopologyConfig cfg = load_config_file(argv[1]);
  cfg.runtime.backend = parse_backend(argv[2]);
  std::string dump_path;
  std::string updates_path;
  for (int i = 4; i < argc; ++i) {
    const std::string kv = argv[i];
    const auto eq = kv.find('=');
    if (eq == std::string::npos) {
      std::fprintf(stderr, "bad option %s\n", kv.c_str());
      return 2;
    }
    const std::string k = kv.substr(0, eq);
    const std::string v = kv.substr(eq + 1);
    if (k == "batch") {
      cfg.runtime.batch_samples_auto = false;
      cfg.runtime.batch_samples = static_cast<std::size_t>(std::stoull(v));
    } else if (k == "launcher") {
      if (v != "cpu" && v != "gpu") throw std::runtime_error("launcher expects cpu or gpu");
      cfg.runtime.cuda_launcher = v == "gpu" ? CudaLauncher::Gpu : CudaLauncher::Cpu;
    } else if (k == "graph_global") {
      if (v != "0" && v != "1") throw std::runtime_error("graph_global expects 0 or 1");
      cfg.runtime.cuda_graph_global = v == "1";
    } else if (k == "graph_window") {
      if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos) {
        throw std::runtime_error("graph_window expects a nonnegative sample count");
      }
      cfg.runtime.cuda_graph_window_samples = std::stoull(v);
    } else if (k == "hostmem") {
      cfg.runtime.cuda_host_memory = parse_cuda_host_memory(v);
    } else if (k == "dump") {
      dump_path = v;
    } else if (k == "updates") {
      updates_path = v;
    } else if (k == "prune") {
      cfg.runtime.prune_threshold_db = std::stod(v);
    } else if (k == "fold") {
      cfg.runtime.prune_fold_to_awgn = (v == "1");
      if (cfg.runtime.prune_fold_to_awgn) {
        // The synthetic source above generates independent, uniform I and Q
        // in [-1,1). Each component has mean square 1/3.
        for (auto& device : cfg.devices) {
          if (!device.tx_mean_power) device.tx_mean_power = 2.0 / 3.0;
        }
      }
    } else if (k == "prep_threads") {
      cfg.runtime.cuda_prep_threads = static_cast<std::size_t>(std::stoull(v));
    } else if (k == "cpu_threads") {
      cfg.runtime.cpu_threads = static_cast<std::size_t>(std::stoull(v));
    } else {
      std::fprintf(stderr, "unknown option %s\n", k.c_str());
      return 2;
    }
  }
  const auto errors = validate_config(cfg);
  for (const auto& e : errors) {
    std::fprintf(stderr, "config error: %s\n", e.c_str());
  }
  if (!errors.empty()) {
    return 3;
  }

  std::multimap<int, std::string> updates;
  if (!updates_path.empty()) {
    std::ifstream in(updates_path);
    if (!in) {
      std::fprintf(stderr, "cannot open %s\n", updates_path.c_str());
      return 5;
    }
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') {
        continue;
      }
      const auto space = line.find(' ');
      if (space == std::string::npos) {
        std::fprintf(stderr, "bad update line: %s\n", line.c_str());
        return 5;
      }
      updates.emplace(std::atoi(line.substr(0, space).c_str()), line.substr(space + 1));
    }
  }

  // The tool calls the manager's request entry directly, so the requests take
  // the same checks as a request received over ZMQ.
  ChannelStateManager channel_state;
  channel_state.configure_updates({.logger = [](std::string_view) {}});
  auto proc = create_channel_processor(cfg, channel_state);
  const ResolvedTopology res = resolve_topology(cfg);

  std::map<std::string, std::uint64_t> seed_of;
  for (const auto& d : cfg.devices) {
    seed_of[d.id] = fnv(d.id.data(), d.id.size(), kFnvOffset);
  }

  // Preserve the input sequence for CPU processing and power measurements.
  // Exercise GPU indexing with rings whose ends fall inside windows.
  std::map<std::string, std::vector<IqSample>> tx;
  std::map<std::string, IqRing> rings;
  std::set<std::string> gpu_ring_devices;
  for (const auto& lane : res.lanes) {
    for (const auto& node : res.nodes) {
      if (lane.dst_node == node.id) {
        auto& buf = tx[lane.src_device];
        buf.resize(std::max(buf.size(), resolve_batch_samples(cfg.runtime, node.sample_rate_hz)));
      }
    }
    if (proc->reads_gpu_ring(lane.dst_node)) {
      gpu_ring_devices.insert(lane.src_device);
    }
    if (proc->indexes_tx_rings(lane.dst_node)) {
      rings.try_emplace(lane.src_device);
    }
  }
  const auto history = proc->tx_history_samples();
  for (auto& [device, ring] : rings) {
    const auto batch = tx.at(device).size();
    ring.reset(batch + 1 + history, batch);
    if (gpu_ring_devices.count(device)) proc->register_gpu_ring(ring.storage());
  }
  for (const auto& node : res.nodes) {
    if (!proc->indexes_tx_rings(node.id)) continue;
    std::vector<TxRingBinding> inputs;
    for (const auto& lane : res.lanes) {
      if (lane.dst_node != node.id) continue;
      const auto& ring = rings.at(lane.src_device);
      inputs.push_back({ring.storage(), ring.capacity()});
    }
    proc->bind_tx_rings(node.id, inputs);
  }

  std::ofstream dump;
  if (!dump_path.empty()) {
    dump.open(dump_path, std::ios::binary | std::ios::trunc);
  }
  std::uint64_t total = kFnvOffset;
  std::size_t calls = 0;
  std::size_t samples = 0;
  std::size_t nonfinite = 0;
  std::size_t applied_updates = 0;
  for (int window = 0; window != windows; ++window) {
    const auto due = updates.equal_range(window);
    for (auto it = due.first; it != due.second; ++it) {
      const std::string reply = channel_state.handle_update(it->second);
      if (reply.find("\"ok\":true") == std::string::npos) {
        std::fprintf(stderr, "update at window %d was rejected: %s\n", window, reply.c_str());
        return 6;
      }
      ++applied_updates;
    }
    for (auto& [device, buf] : tx) {
      fill(buf, seed_of[device] + static_cast<std::uint64_t>(window) * 7919ULL);
      if (auto it = rings.find(device); it != rings.end()) {
        auto& ring = it->second;
        const auto start = ring.next_sequence();
        ring.discard_before(start > history ? start - history : 0);
        if (!ring.push(buf)) throw std::runtime_error("fingerprint TX ring overflow");
        if (gpu_ring_devices.count(device)) {
          for (const auto block : ring.stored(start, buf.size())) {
            if (!block.empty()) proc->copy_to_gpu_ring(block);
          }
        }
      }
    }
    struct NodeBuffers {
      std::vector<SuperpositionInput> in;
      std::vector<std::vector<IqSample>> storage;
      std::vector<std::span<IqSample>> rows;
    };
    std::vector<NodeBuffers> buffers;
    buffers.reserve(res.nodes.size());
    std::vector<ReceiverWindow> ready;
    for (const auto& node : res.nodes) {
      std::vector<const LaneConfig*> incoming;
      for (const auto& lane : res.lanes) {
        if (lane.dst_node == node.id) {
          incoming.push_back(&lane);
        }
      }
      if (incoming.empty()) {
        continue;
      }
      const std::size_t count = resolve_batch_samples(cfg.runtime, node.sample_rate_hz);
      const bool need_samples = !proc->indexes_tx_rings(node.id);
      auto& [in, storage, rows] = buffers.emplace_back();
      in.resize(incoming.size());
      for (std::size_t k = 0; k != incoming.size(); ++k) {
        in[k].link_key = incoming[k]->key;
        in[k].model = find_model(cfg, incoming[k]->model_id);
        if (need_samples) {
          in[k].samples = std::span<const IqSample>(tx.at(incoming[k]->src_device).data(), count);
        }
        in[k].rx_port = incoming[k]->rx_port;
        in[k].tx_port = incoming[k]->tx_port;
      }
      const ModelConfig* rx_model = node.rx_model.empty() ? nullptr : find_model(cfg, node.rx_model);
      storage.resize(node.rx_ports.size(), std::vector<IqSample>(count));
      for (auto& s : storage) {
        rows.emplace_back(s);
      }
      if (cfg.runtime.cuda_graph_global) {
        auto& w = channel_state.begin_window(node.id, in, rows.size(), count);
        ready.push_back({node.id, w, in, rx_model, node.sample_rate_hz, rows});
        continue;
      }
      proc->process_superposition(node.id, in, rx_model, node.sample_rate_hz,
                                  std::span<std::span<IqSample>>(rows));
      if (cfg.runtime.gpu_launcher()) {
        const auto stats = proc->launcher_stats(node.id);
        if (stats.host_starts != 1 || stats.completed_windows != static_cast<std::uint64_t>(window + 1) ||
            stats.selected_windows != 0) {  // This client supplies explicit spans, without broker clocks.
          throw std::runtime_error("unexpected GPU launcher progress for " + node.id);
        }
      }
      if (const auto limit = cfg.runtime.cuda_graph_window_samples) {
        const auto iterations = *limit ? 1 + (count - 1) / *limit : 1;
        if (proc->last_timings().cuda_graph_iterations != iterations) {
          throw std::runtime_error("unexpected CUDA graph iteration count for " + node.id);
        }
      }
    }
    if (!ready.empty()) {
      proc->process_windows(ready);
      const auto stats = proc->graph_stats();
      if (stats.launches != static_cast<std::uint64_t>(window + 1) ||
          stats.receivers != stats.launches * ready.size()) {
        throw std::runtime_error("expected a single global CUDA graph launch per batch");
      }
      for (const auto& r : ready) {
        const auto limit = cfg.runtime.cuda_graph_window_samples.value_or(0);
        const auto iterations = limit ? 1 + (r.window.length - 1) / limit : 1;
        if (r.window.gpu_iterations != iterations) throw std::runtime_error("wrong global iteration count");
        channel_state.complete_window(r.window);
      }
    }
    for (const auto& node : buffers) {
      for (const auto& s : node.storage) {
        total = fnv(s.data(), s.size() * sizeof(IqSample), total);
        samples += s.size();
        for (const auto& x : s) {
          if (!std::isfinite(x.i) || !std::isfinite(x.q)) {
            ++nonfinite;
          }
        }
        if (dump.is_open()) {
          dump.write(reinterpret_cast<const char*>(s.data()),
                     static_cast<std::streamsize>(s.size() * sizeof(IqSample)));
        }
      }
      ++calls;
    }
  }
  // The GPU rings go before the buffers they copy from.
  proc->release_gpu_rings();
  std::printf("backend=%s calls=%zu samples=%zu updates=%zu nonfinite=%zu fingerprint=%016llx\n",
              proc->backend_name(), calls, samples, applied_updates, nonfinite,
              static_cast<unsigned long long>(total));
  return calls == 0 ? 4 : 0;
}

} // namespace

int main(int argc, char** argv)
{
  try {
    return run(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "exception: %s\n", e.what());
    return 7;
  }
}
