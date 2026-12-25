#include "TestAllocations.h"

#include <atomic>
#include <cstdlib>
#include <malloc.h>
#include <new>

namespace
{
    std::atomic<std::uint64_t> processAllocations{};
    thread_local bool watching = false;
    thread_local std::size_t heapUses = 0;

    void NoteHeapUse() noexcept
    {
        if (watching)
            ++heapUses;
    }
} // namespace

std::uint64_t ProcessAllocationCount() noexcept
{
    return processAllocations.load();
}

AllocationWatch::AllocationWatch() noexcept : wasWatching_(watching), countBefore_(heapUses)
{
    watching = true;
}

AllocationWatch::~AllocationWatch()
{
    watching = wasWatching_;
}

std::size_t AllocationWatch::Count() const noexcept
{
    return heapUses - countBefore_;
}

// The test executable's own global allocation functions: plain malloc and free, with a count. The array and nothrow
// forms of the runtime call these.
_Ret_notnull_ _Post_writable_byte_size_(size) void* operator new(const std::size_t size)
{
    ++processAllocations;
    NoteHeapUse();
    if (void* const memory = std::malloc(size == 0 ? 1 : size))
        return memory;
    throw std::bad_alloc();
}
_Ret_notnull_ _Post_writable_byte_size_(size) void* operator new(const std::size_t size, const std::align_val_t alignment)
{
    ++processAllocations;
    NoteHeapUse();
    if (void* const memory = _aligned_malloc(size == 0 ? 1 : size, static_cast<std::size_t>(alignment)))
        return memory;
    throw std::bad_alloc();
}
void operator delete(void* const memory) noexcept
{
    if (memory != nullptr)
        NoteHeapUse();
    std::free(memory);
}
void operator delete(void* const memory, std::size_t) noexcept
{
    operator delete(memory);
}
void operator delete(void* const memory, std::align_val_t) noexcept
{
    if (memory != nullptr)
        NoteHeapUse();
    _aligned_free(memory);
}
void operator delete(void* const memory, std::size_t, const std::align_val_t alignment) noexcept
{
    operator delete(memory, alignment);
}
