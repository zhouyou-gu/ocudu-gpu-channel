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

#include <memory>
#include <utility>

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

} // namespace ocgtest
