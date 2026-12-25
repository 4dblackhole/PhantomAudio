#pragma once

// The CPU test program's own operator new and delete (TestAllocations.cpp) count what is asked of the heap, so that a
// test can check that some code asks nothing of it.

#include <cstddef>
#include <cstdint>

// Allocations of this process so far, on any thread.
[[nodiscard]] std::uint64_t ProcessAllocationCount() noexcept;

// Counts what this thread asks of the heap (allocations and frees) while one of these is alive.
class AllocationWatch final
{
public:
    AllocationWatch() noexcept;
    ~AllocationWatch();
    AllocationWatch(const AllocationWatch&) = delete;
    AllocationWatch& operator=(const AllocationWatch&) = delete;

    [[nodiscard]] std::size_t Count() const noexcept;

private:
    bool wasWatching_{};
    std::size_t countBefore_{};
};
