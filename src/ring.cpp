#include "ocudu_gpu_channel/ring.h"
#include <algorithm>

namespace ocg {

IqRing::IqRing(std::size_t capacity_samples, std::size_t wrap_extension)
{
  reset(capacity_samples, wrap_extension);
}

void IqRing::reset(std::size_t capacity_samples, std::size_t wrap_extension)
{
  capacity_ = capacity_samples;
  extension_ = std::min(wrap_extension, capacity_samples);
  buffer_.assign(capacity_ + extension_, {});
  next_sequence_ = 0;
  start_ = 0;
  size_ = 0;
}

bool IqRing::push(std::span<const IqSample> samples)
{
  if (samples.empty()) {
    return true;
  }
  if (samples.size() > capacity_ || size_ + samples.size() > capacity_) {
    return false;
  }

  // At most two contiguous block copies (before and after the wrap) instead
  // of a per-sample modulo: a 1 ms slot is 23k+ samples, and the per-sample
  // loop was the whole cost of the broker's ring stages.
  const std::size_t tail = (start_ + size_) % capacity_;
  const std::size_t first = std::min(samples.size(), capacity_ - tail);
  std::copy(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(first), buffer_.begin() + static_cast<std::ptrdiff_t>(tail));
  std::copy(samples.begin() + static_cast<std::ptrdiff_t>(first), samples.end(), buffer_.begin());
  repeat_in_extension(tail, tail + first);
  repeat_in_extension(0, samples.size() - first);
  size_ += samples.size();
  next_sequence_ += samples.size();
  return true;
}

bool IqRing::read(std::uint64_t sequence, std::span<IqSample> out) const
{
  if (out.empty()) {
    return true;
  }
  if (sequence < earliest_sequence() || sequence + out.size() > next_sequence_ || buffer_.empty()) {
    return false;
  }

  const auto offset = static_cast<std::size_t>(sequence - earliest_sequence());
  const std::size_t head = (start_ + offset) % capacity_;
  const std::size_t first = std::min(out.size(), capacity_ - head);
  std::copy(buffer_.begin() + static_cast<std::ptrdiff_t>(head),
            buffer_.begin() + static_cast<std::ptrdiff_t>(head + first), out.begin());
  std::copy(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(out.size() - first),
            out.begin() + static_cast<std::ptrdiff_t>(first));
  return true;
}

void IqRing::repeat_in_extension(std::size_t begin, std::size_t end)
{
  end = std::min(end, extension_);
  if (begin < end) {
    std::copy(buffer_.begin() + static_cast<std::ptrdiff_t>(begin), buffer_.begin() + static_cast<std::ptrdiff_t>(end),
              buffer_.begin() + static_cast<std::ptrdiff_t>(capacity_ + begin));
  }
}

void IqRing::discard_before(std::uint64_t sequence)
{
  const std::uint64_t earliest = earliest_sequence();
  if (sequence <= earliest || size_ == 0) {
    return;
  }

  if (sequence >= next_sequence_) {
    // Keep the tail where it is: a producer may hold a reserve()d span there.
    start_ = (start_ + size_) % capacity_;
    size_ = 0;
    return;
  }

  const auto discard_count = static_cast<std::size_t>(sequence - earliest);
  start_ = (start_ + discard_count) % capacity_;
  size_ -= discard_count;
}

std::span<const IqSample> IqRing::view(std::uint64_t sequence, std::size_t count) const
{
  if (count == 0 || buffer_.empty() || sequence < earliest_sequence() || sequence + count > next_sequence_) {
    return {};
  }
  const auto offset = static_cast<std::size_t>(sequence - earliest_sequence());
  const std::size_t head = (start_ + offset) % capacity_;
  if (head + count > capacity_ + extension_) {
    return {};
  }
  return std::span<const IqSample>(buffer_.data() + head, count);
}

std::array<std::span<const IqSample>, 3> IqRing::stored(std::uint64_t sequence, std::size_t count) const
{
  std::array<std::span<const IqSample>, 3> blocks{};
  if (count == 0 || sequence < earliest_sequence() || sequence + count > next_sequence_) {
    return blocks;
  }
  const auto offset = static_cast<std::size_t>(sequence - earliest_sequence());
  const std::size_t head = (start_ + offset) % capacity_;
  const std::size_t first = std::min(count, capacity_ - head);
  const std::size_t wrapped = count - first;
  // The part up to the end of the ring. When the range wraps, the repeat of
  // its wrapped part starts right there, in the wrap extension.
  blocks[0] = std::span<const IqSample>(buffer_.data() + head, first + std::min(wrapped, extension_));
  blocks[1] = std::span<const IqSample>(buffer_.data(), wrapped);
  if (head < extension_) {
    blocks[2] = std::span<const IqSample>(buffer_.data() + capacity_ + head, std::min(head + first, extension_) - head);
  }
  return blocks;
}

std::span<IqSample> IqRing::reserve(std::size_t count)
{
  if (count == 0 || buffer_.empty() || size_ + count > capacity_) {
    return {};
  }
  const std::size_t tail = (start_ + size_) % capacity_;
  if (tail + count > capacity_) {
    return {};
  }
  return std::span<IqSample>(buffer_.data() + tail, count);
}

void IqRing::commit(std::size_t count)
{
  if (extension_ != 0) {
    const std::size_t tail = (start_ + size_) % capacity_;
    repeat_in_extension(tail, tail + count);
  }
  size_ += count;
  next_sequence_ += count;
}

} // namespace ocg
