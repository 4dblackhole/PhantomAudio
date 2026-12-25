#pragma once

#include <utility>

namespace PhantomAudio
{
// Owns one Win32 handle (an event, a thread) and closes it when reset or destroyed. Both nullptr and
// INVALID_HANDLE_VALUE mean "no handle" (CreateEvent fails with the first, CreateFile with the second), so Get() is
// nullptr whenever nothing is held. This header does not include Windows.h: a HANDLE is a void*.
class UniqueHandle final
{
public:
    using Native = void*;

    UniqueHandle() noexcept = default;
    explicit UniqueHandle(Native handle) noexcept;
    ~UniqueHandle();
    UniqueHandle(UniqueHandle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept
    {
        if (this != &other)
            Reset(std::exchange(other.handle_, nullptr));
        return *this;
    }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    [[nodiscard]] Native Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }
    // Closes the held handle, then holds `handle`.
    void Reset(Native handle = nullptr) noexcept;

private:
    Native handle_{};
};

} // namespace PhantomAudio
