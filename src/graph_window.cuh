#pragma once

#include "device_steps.cuh"

namespace ocg {

// Each mapped RX ring may have a different address, including when a row
// crosses the end of its ring. Copied output is packed at the current stride.
constexpr int kMaxDirectRows = 16;
struct OutputRowTable {
  IqSample* base = nullptr;
  const std::uint64_t* selected_count = nullptr;
  // During GPU replay the broker's row addresses change behind a fixed
  // mapped table. Direct stream launches supply the addresses by value.
  IqSample* const* rows = nullptr;
  IqSample* ptr[kMaxDirectRows] = {};
  bool operator==(const OutputRowTable&) const = default;
};

__device__ __host__ inline IqSample* output_row(const OutputRowTable& t, int r, std::size_t count)
{
  if (t.rows) return t.rows[r];
  return t.ptr[0] != nullptr ? t.ptr[r] : t.base + static_cast<std::size_t>(r) * count;
}

// A submission keeps one channel state and one set of input and output
// reservations. Never look beyond this range into a later channel update.
struct GraphProgress {
  int ready = 0;
  int offset = 0;
  int length = 0;
  int iterations = 0;
};

struct GraphWindow {
  GraphProgress progress;
  // Output stride and capacity. The selected range can be shorter.
  int count;
  const int* available;
  int sources_count;
  int limit;
  int active;
  int rows;
  int rx_count;
  int rx_stride;
  float sample_rate;
  const DeviceLinkState* states;
  DeviceFading fading;
  const int* active_edges;
  const int* active_sources;
  const int* row_begin;
  DeviceEdgeSteps edges;
  const GpuStep* rx_steps;
  const IqSample* host_staged;
  IqSample* staged;
  OutputRowTable output;
  DeviceSourceTable sources;
};

// Both launchers use the stream kernels with identical arguments and grids.
void* channel_entry();

// Kernel entry point defined alongside the stream kernel in device_channel.cu.
void* graph_channel_entry();

// Both stages read the same immutable node descriptors. K1 writes the
// following interval while K2 reads the preceding interval of each edge row.
struct GraphBatch {
  GraphWindow** windows;
  int round;
  int rounds;
};

void* global_channel_entry();

} // namespace ocg
