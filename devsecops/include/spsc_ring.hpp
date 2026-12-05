#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace opsd {

/// Bounded single-producer/single-consumer queue.
/// One thread owns push(); one thread owns pop(). A full queue rejects the
/// newest item rather than making the producer mutate the consumer index.
template <typename T> class SpscRing {
  static_assert(std::atomic<std::size_t>::is_always_lock_free,
                "SpscRing requires lock-free size_t atomics");

public:
  explicit SpscRing(std::size_t capacity)
      : slots_(capacity == 0 ? 1 : capacity),
        mask_((slots_.size() & (slots_.size() - 1)) == 0 ? slots_.size() - 1
                                                         : 0) {}

  SpscRing(const SpscRing &) = delete;
  SpscRing &operator=(const SpscRing &) = delete;

  [[nodiscard]] bool try_push(const T &value) noexcept {
    const auto head = head_.load(std::memory_order_relaxed);
    const auto tail = tail_.load(std::memory_order_acquire);
    if (head - tail >= slots_.size()) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    slots_[index_for(head)] = value;
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool try_pop(T &value) noexcept {
    const auto tail = tail_.load(std::memory_order_relaxed);
    const auto head = head_.load(std::memory_order_acquire);
    if (tail == head) {
      return false;
    }
    value = slots_[index_for(tail)];
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }
  [[nodiscard]] std::uint64_t dropped() const noexcept {
    return dropped_.load(std::memory_order_relaxed);
  }

private:
  [[nodiscard]] std::size_t index_for(std::size_t sequence) const noexcept {
    // The default capacities are powers of two, so the hot path avoids the
    // integer division required by modulo. Keep arbitrary configured sizes
    // supported as a compatibility fallback.
    return mask_ != 0 ? (sequence & mask_) : (sequence % slots_.size());
  }

  std::vector<T> slots_;
  const std::size_t mask_;
  alignas(64) std::atomic<std::size_t> head_{0}; // producer-owned
  alignas(64) std::atomic<std::size_t> tail_{0}; // consumer-owned
  alignas(64) std::atomic<std::uint64_t> dropped_{0};
};

} // namespace opsd