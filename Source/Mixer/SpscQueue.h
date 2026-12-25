#pragma once

#include "Mixer/FixedStorage.h"

#include <atomic>
#include <cstddef>
#include <optional>
#include <type_traits>

namespace PhantomAudio
{
// A queue between exactly two threads: one pushes, the other pops, and neither ever waits for the other (no lock).
// Its room is allocated once, by the constructor. Values are copied as bytes, so only trivially copyable ones go in.
template <class Value>
    requires std::is_trivially_copyable_v<Value>
class SpscQueue final
{
public:
    // Holds up to `capacity` values at once.
    explicit SpscQueue(const std::size_t capacity) : slots_(capacity + 1) {}
    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    [[nodiscard]] std::size_t Capacity() const noexcept { return slots_.size() - 1; }

    // Pushing thread only. False when the queue is full; nothing is pushed then.
    [[nodiscard]] bool TryPush(const Value& value) noexcept
    {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        const std::size_t next = Next(tail);
        if (next == head_.load(std::memory_order_acquire))
            return false;
        slots_[tail] = value;
        tail_.store(next, std::memory_order_release);
        return true;
    }

    // Popping thread only. Empty when nothing waits.
    [[nodiscard]] std::optional<Value> TryPop() noexcept
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_.load(std::memory_order_acquire))
            return std::nullopt;
        const Value value = slots_[head];
        head_.store(Next(head), std::memory_order_release);
        return value;
    }

    // Either thread, while the other one is not running: forgets what waits.
    void Clear() noexcept
    {
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_release);
    }

private:
    [[nodiscard]] std::size_t Next(const std::size_t index) const noexcept
    {
        return index + 1 == slots_.size() ? 0 : index + 1;
    }

    // One more slot than the capacity: a full queue and an empty one stay apart.
    FixedArray<Value> slots_;
    // The slot the popping thread takes next; only it writes this.
    std::atomic<std::size_t> head_{};
    // The slot the pushing thread fills next; only it writes this.
    std::atomic<std::size_t> tail_{};
};

} // namespace PhantomAudio
