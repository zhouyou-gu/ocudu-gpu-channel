#pragma once
// Processors for tests, each with a channel state manager of its own.
//
// In the emulator the application owns the channel state manager and hands it
// to the broker and to the backend. A test that needs only a processor uses
// these types, which keep the manager beside the processor and destroy it
// after the processor.

#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/cpu_backend.h"
#include "ocudu_gpu_channel/processing.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ocgtest {

struct OwnChannelState {
  ocg::ChannelStateManager state;
};

// A CPU processor that the test prepares itself, or leaves unprepared.
class CpuProcessor : private OwnChannelState, public ocg::CpuChannelProcessor {
public:
  CpuProcessor() : ocg::CpuChannelProcessor(state) {}
};

// The prepared processor that ocg::create_channel_processor() builds for a
// topology. Used like the pointer that function returns.
class Processor {
public:
  Processor() = default;
  explicit Processor(const ocg::TopologyConfig& config)
      : state_(std::make_unique<ocg::ChannelStateManager>()),
        processor_(ocg::create_channel_processor(config, *state_))
  {
  }
  Processor(Processor&&) = default;
  Processor& operator=(Processor&& other) noexcept
  {
    processor_.reset();
    state_ = std::move(other.state_);
    processor_ = std::move(other.processor_);
    return *this;
  }

  ocg::ChannelProcessor* operator->() const { return processor_.get(); }
  ocg::ChannelProcessor& operator*() const { return *processor_; }
  ocg::ChannelProcessor* get() const { return processor_.get(); }

private:
  // The manager is declared first, so it is destroyed last.
  std::unique_ptr<ocg::ChannelStateManager> state_;
  std::unique_ptr<ocg::ChannelProcessor> processor_;
};

inline Processor create_processor(const ocg::TopologyConfig& config)
{
  return Processor(config);
}

// The GPU rings of one window that a test drives without a broker.
//
// A node that reads GPU rings takes its input samples from GPU rings only. In
// the emulator the broker registers a GPU ring for each TX ring, and the puller
// copies arriving samples to it. A test has neither, so for one window this
// does their part: each input buffer is registered as a GPU ring and copied to
// it, and the GPU rings are released when the object goes. For any other node
// it does nothing.
class WindowGpuRings {
public:
  WindowGpuRings(ocg::ChannelProcessor& processor,
                 const std::string& dst_key,
                 const std::vector<ocg::SuperpositionInput>& inputs)
      : processor_(processor), used_(processor.reads_gpu_ring(dst_key))
  {
    if (!used_) {
      return;
    }
    try {
      std::vector<std::span<const ocg::IqSample>> registered;
      for (const auto& input : inputs) {
        bool seen = input.samples.empty();
        for (const auto& buffer : registered) {
          seen = seen || (buffer.data() == input.samples.data() && buffer.size() == input.samples.size());
        }
        if (!seen) {
          processor_.register_gpu_ring(input.samples);
          registered.push_back(input.samples);
        }
      }
      for (const auto& buffer : registered) {
        processor_.copy_to_gpu_ring(buffer);
      }
    } catch (...) {
      processor_.release_gpu_rings();
      throw;
    }
  }
  ~WindowGpuRings()
  {
    if (used_) {
      processor_.release_gpu_rings();
    }
  }
  WindowGpuRings(const WindowGpuRings&) = delete;
  WindowGpuRings& operator=(const WindowGpuRings&) = delete;

private:
  ocg::ChannelProcessor& processor_;
  bool used_;
};

// process_superposition() for a test: the same call, with the input samples
// in GPU rings where the node reads GPU rings. `output` is one row or a span
// of rows.
template <typename Output>
void run_window(ocg::ChannelProcessor& processor,
                const std::string& dst_key,
                const std::vector<ocg::SuperpositionInput>& inputs,
                const ocg::ModelConfig* rx_model,
                std::uint64_t sample_rate_hz,
                Output&& output)
{
  const WindowGpuRings gpu_rings(processor, dst_key, inputs);
  processor.process_superposition(dst_key, inputs, rx_model, sample_rate_hz, std::forward<Output>(output));
}

} // namespace ocgtest
