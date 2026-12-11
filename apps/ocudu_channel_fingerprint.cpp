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
//     hyst=<dB>         runtime.prune_hysteresis_db
//     fold=1            runtime.prune_fold_to_awgn
//     prep_threads=<n>  runtime.cuda_prep_threads
//     cpu_threads=<n>   runtime.cpu_threads
//     batch=<samples>   runtime.batch_samples
//     hostmem=<mode>    runtime.cuda_host_memory
//     updates=<file>    channel updates, one per line: "<window> <JSON request>".
//                       Each request is handed to the channel state manager
//                       before the first call of that window. Lines starting with # are
//                       skipped.
//     dump=<file>       also write the raw output samples
#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/processing.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <span>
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
  bool gpu_ring = false;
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
    } else if (k == "hostmem") {
      cfg.runtime.cuda_host_memory = parse_cuda_host_memory(v);
    } else if (k == "dump") {
      dump_path = v;
    } else if (k == "updates") {
      updates_path = v;
    } else if (k == "prune") {
      cfg.runtime.prune_threshold_db = std::stod(v);
    } else if (k == "hyst") {
      cfg.runtime.prune_hysteresis_db = std::stod(v);
    } else if (k == "fold") {
      cfg.runtime.prune_fold_to_awgn = (v == "1");
    } else if (k == "prep_threads") {
      cfg.runtime.cuda_prep_threads = static_cast<std::size_t>(std::stoull(v));
    } else if (k == "gpu_ring") {
      gpu_ring = (v == "1");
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

  // gpu_ring=1: every source device keeps one buffer for the whole
  // run, registered as a GPU ring. Each window's samples are written to it and
  // copied to the GPU ring before the nodes read them. The samples of a window
  // are the same as without the option, so the fingerprint must be too.
  std::map<std::string, std::vector<IqSample>> ring_src;
  if (gpu_ring) {
    for (const auto& lane : res.lanes) {
      for (const auto& node : res.nodes) {
        if (lane.dst_node == node.id) {
          auto& buf = ring_src[lane.src_device];
          buf.resize(std::max(buf.size(), resolve_batch_samples(cfg.runtime, node.sample_rate_hz)));
        }
      }
    }
    for (const auto& [device, buf] : ring_src) {
      proc->register_gpu_ring(buf);
    }
  }
  std::size_t gpu_ring_calls = 0;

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
    for (auto& [device, buf] : ring_src) {
      fill(buf, seed_of[device] + static_cast<std::uint64_t>(window) * 7919ULL);
      proc->copy_to_gpu_ring(buf);
    }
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
      std::map<std::string, std::vector<IqSample>> src;
      for (const auto* lane : incoming) {
        if (gpu_ring) {
          break;
        }
        auto [it, fresh] = src.try_emplace(lane->src_device);
        if (fresh) {
          it->second.resize(count);
          fill(it->second, seed_of[lane->src_device] + static_cast<std::uint64_t>(window) * 7919ULL);
        }
      }
      std::vector<SuperpositionInput> in(incoming.size());
      for (std::size_t k = 0; k != incoming.size(); ++k) {
        in[k].link_key = incoming[k]->key;
        in[k].model = find_model(cfg, incoming[k]->model_id);
        in[k].samples = gpu_ring ? std::span<const IqSample>(ring_src[incoming[k]->src_device].data(), count)
                                 : std::span<const IqSample>(src[incoming[k]->src_device]);
        in[k].rx_port = incoming[k]->rx_port;
        in[k].tx_port = incoming[k]->tx_port;
      }
      const ModelConfig* rx_model = node.rx_model.empty() ? nullptr : find_model(cfg, node.rx_model);
      std::vector<std::vector<IqSample>> storage(node.rx_ports.size(), std::vector<IqSample>(count));
      std::vector<std::span<IqSample>> rows;
      for (auto& s : storage) {
        rows.emplace_back(s);
      }
      proc->process_superposition(node.id, in, rx_model, node.sample_rate_hz,
                                  std::span<std::span<IqSample>>(rows));
      for (const auto& s : storage) {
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
      if (proc->last_timings().gpu_ring) {
        ++gpu_ring_calls;
      }
    }
  }
  if (gpu_ring) {
    std::printf("gpu_ring_calls=%zu\n", gpu_ring_calls);
  }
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
