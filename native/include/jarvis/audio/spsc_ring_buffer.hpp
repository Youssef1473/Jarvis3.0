#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <new>
#include <span>
#include <stdexcept>
#include <vector>

namespace jarvis::audio {

/// Header-only lock-free power-of-2 Single-Producer Single-Consumer ring buffer.
/// Uses std::memory_order_acquire and std::memory_order_release exclusively
/// with zero mutexes and zero dynamic allocations after construction.
template <typename T>
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(std::size_t capacity_pow2)
        : buffer_(validate_capacity(capacity_pow2)),
          mask_(capacity_pow2 - 1) {}

    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;
    SpscRingBuffer(SpscRingBuffer&&) = delete;
    SpscRingBuffer& operator=(SpscRingBuffer&&) = delete;

    [[nodiscard]] std::size_t capacity() const noexcept {
        return buffer_.size();
    }

    [[nodiscard]] std::size_t usable_capacity() const noexcept {
        return buffer_.size() - 1;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        const std::size_t head = head_.load(std::memory_order_acquire);
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        return (head - tail) & mask_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) ==
               tail_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool push(const T& item) noexcept {
        const std::size_t head = head_.load(std::memory_order_acquire);
        const std::size_t next = (head + 1) & mask_;
        if (next == tail_.load(std::memory_order_acquire)) {
            return false;
        }
        buffer_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool pop(T& item) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        item = buffer_[tail];
        tail_.store((tail + 1) & mask_, std::memory_order_release);
        return true;
    }

    /// Producer-only bulk push. Returns the number of elements written.
    [[nodiscard]] std::size_t push_bulk(std::span<const T> items) noexcept {
        const std::size_t head = head_.load(std::memory_order_acquire);
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        const std::size_t free_slots = (tail - head - 1) & mask_;
        const std::size_t to_write = std::min(items.size(), free_slots);
        if (to_write == 0) {
            return 0;
        }

        const std::size_t first_chunk = std::min(to_write, buffer_.size() - head);
        std::copy_n(items.data(), first_chunk, buffer_.data() + head);
        if (to_write > first_chunk) {
            std::copy_n(items.data() + first_chunk, to_write - first_chunk, buffer_.data());
        }

        head_.store((head + to_write) & mask_, std::memory_order_release);
        return to_write;
    }

    /// Consumer-only bulk pop. Returns the number of elements read.
    [[nodiscard]] std::size_t pop_bulk(std::span<T> out) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        const std::size_t head = head_.load(std::memory_order_acquire);
        const std::size_t available = (head - tail) & mask_;
        const std::size_t to_read = std::min(out.size(), available);
        if (to_read == 0) {
            return 0;
        }

        const std::size_t first_chunk = std::min(to_read, buffer_.size() - tail);
        std::copy_n(buffer_.data() + tail, first_chunk, out.data());
        if (to_read > first_chunk) {
            std::copy_n(buffer_.data(), to_read - first_chunk, out.data() + first_chunk);
        }

        tail_.store((tail + to_read) & mask_, std::memory_order_release);
        return to_read;
    }

    /// Consumer-side (or stopped-stream) flush: advances tail_ to head_.
    void clear() noexcept {
        const std::size_t head = head_.load(std::memory_order_acquire);
        tail_.store(head, std::memory_order_release);
    }

private:
    static std::size_t validate_capacity(std::size_t cap) {
        if (cap < 2 || (cap & (cap - 1)) != 0) {
            throw std::invalid_argument("SpscRingBuffer capacity must be a power of 2 >= 2");
        }
        return cap;
    }

    std::vector<T> buffer_;
    std::size_t mask_{0};

    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};
};

}  // namespace jarvis::audio
