#pragma once

#include "ocudu_gpu_channel/iq.h"
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ocg {

class IqRing {
public:
  // `wrap_extension` adds that many samples of storage past the end of the
  // ring. They repeat the first `wrap_extension` samples of the storage, so a
  // range that wraps is one block of storage when its part past the end fits
  // the extension, and view() returns it. Zero keeps the plain ring.
  explicit IqRing(std::size_t capacity_samples = 0, std::size_t wrap_extension = 0);

  void reset(std::size_t capacity_samples, std::size_t wrap_extension = 0);
  bool push(std::span<const IqSample> samples);
  bool read(std::uint64_t sequence, std::span<IqSample> out) const;
  void discard_before(std::uint64_t sequence);

  // Read-only view of [sequence, sequence + count) straight into the storage,
  // or an empty span when the range wraps past the wrap extension or is not
  // buffered. It stays valid until the range is discarded: push() only writes
  // free space.
  std::span<const IqSample> view(std::uint64_t sequence, std::size_t count) const;
  // The whole storage, wrap extension included.
  std::span<const IqSample> storage() const { return buffer_; }
  // The blocks of storage that hold the buffered range [sequence, sequence +
  // count), with their repeats in the wrap extension. Unused entries are empty.
  // A copy of the storage elsewhere is brought up to date by copying these.
  std::array<std::span<const IqSample>, 3> stored(std::uint64_t sequence, std::size_t count) const;
  // Writable storage for the next `count` samples when the free space at the
  // tail is contiguous, else an empty span. Nothing is visible to readers
  // until commit(count); the single producer may fill it without the lock.
  std::span<IqSample> reserve(std::size_t count);
  void commit(std::size_t count);

  std::size_t capacity() const { return capacity_; }
  std::size_t size() const { return size_; }
  std::size_t free_capacity() const { return capacity_ - size_; }
  std::uint64_t earliest_sequence() const { return next_sequence_ - size_; }
  std::uint64_t next_sequence() const { return next_sequence_; }

private:
  // Repeats storage [begin, end) in the wrap extension where it lies in the
  // first `extension_` samples.
  void repeat_in_extension(std::size_t begin, std::size_t end);

  // capacity_ samples of ring, then extension_ samples of wrap extension.
  std::vector<IqSample> buffer_;
  std::size_t capacity_ = 0;
  std::size_t extension_ = 0;
  std::uint64_t next_sequence_ = 0;
  std::size_t start_ = 0;
  std::size_t size_ = 0;
};

} // namespace ocg
