#include "Support/UniqueHandle.h"

#include <Windows.h>

#include <type_traits>

namespace PhantomAudio
{
static_assert(std::is_same_v<UniqueHandle::Native, HANDLE>, "UniqueHandle holds a HANDLE without Windows.h");

namespace
{
    [[nodiscard]] HANDLE Held(const HANDLE handle) noexcept
    {
        return handle == INVALID_HANDLE_VALUE ? nullptr : handle;
    }
}

UniqueHandle::UniqueHandle(const Native handle) noexcept : handle_(Held(handle))
{
}

UniqueHandle::~UniqueHandle()
{
    Reset();
}

void UniqueHandle::Reset(const Native handle) noexcept
{
    if (handle_ != nullptr)
        CloseHandle(handle_);
    handle_ = Held(handle);
}

} // namespace PhantomAudio
