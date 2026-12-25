#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <span>
#include <type_traits>

namespace PhantomAudio
{
// Storage the mixer's thread may use: allocated once and then only indexed. Unlike std::vector it has no iterator
// checking, which in a debug build of the standard library takes a lock shared by every thread of the process.

// An array of a size chosen once; its elements start value-initialized.
template <class Value>
class FixedArray final
{
public:
    FixedArray() = default;
    explicit FixedArray(const std::size_t size) : items_(std::make_unique<Value[]>(size)), size_(size) {}

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] Value* data() noexcept { return items_.get(); }
    [[nodiscard]] const Value* data() const noexcept { return items_.get(); }
    [[nodiscard]] Value& operator[](const std::size_t index) noexcept { return items_[index]; }
    [[nodiscard]] const Value& operator[](const std::size_t index) const noexcept { return items_[index]; }
    [[nodiscard]] Value* begin() noexcept { return items_.get(); }
    [[nodiscard]] Value* end() noexcept { return items_.get() + size_; }
    [[nodiscard]] const Value* begin() const noexcept { return items_.get(); }
    [[nodiscard]] const Value* end() const noexcept { return items_.get() + size_; }

private:
    std::unique_ptr<Value[]> items_;
    std::size_t size_{};
};

// A list that grows up to a capacity chosen once. Its values are copied as bytes when it shifts them.
template <class Value>
    requires std::is_trivially_copyable_v<Value>
class FixedList final
{
public:
    FixedList() = default;
    explicit FixedList(const std::size_t capacity) : room_(capacity) {}

    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] bool IsFull() const noexcept { return count_ == room_.size(); }
    [[nodiscard]] std::span<Value> Items() noexcept { return {room_.data(), count_}; }
    [[nodiscard]] std::span<const Value> Items() const noexcept { return {room_.data(), count_}; }

    void Clear() noexcept { count_ = 0; }
    // A full list takes nothing more: the value is dropped.
    void PushBack(const Value& value) noexcept { InsertAt(count_, value); }
    void InsertAt(const std::size_t index, const Value& value) noexcept
    {
        if (IsFull())
            return;
        Value* const items = room_.data();
        std::copy_backward(items + index, items + count_, items + count_ + 1);
        items[index] = value;
        ++count_;
    }
    void EraseFront(const std::size_t count) noexcept
    {
        Value* const items = room_.data();
        std::copy(items + count, items + count_, items);
        count_ -= count;
    }
    template <class Predicate>
    void EraseIf(Predicate predicate) noexcept
    {
        Value* const items = room_.data();
        count_ = static_cast<std::size_t>(std::remove_if(items, items + count_, predicate) - items);
    }

private:
    FixedArray<Value> room_;
    std::size_t count_{};
};

} // namespace PhantomAudio
