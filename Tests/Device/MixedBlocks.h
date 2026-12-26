#pragma once
// When a timeline is mixed, by the blocks a device asked for: what stays the same whatever the device does.

#include <cstddef>
#include <cstdint>
#include <span>

// A block a device asked for: when, in frames of system time, its frames, and the clock as it left it.
struct MixedBlock
{
    std::int64_t asked{};
    std::uint32_t frames{};
    std::uint64_t clock{};
};

// The system time less the clock, in frames, on the mean over the time from the first block to the last. The clock stands
// where a block left it until the next is asked for.
[[nodiscard]] inline double MixedLine(const std::span<const MixedBlock> blocks) noexcept
{
    if (blocks.empty())
        return 0.0;
    const auto lineAt = [](const std::int64_t time, const MixedBlock& block) {
        return static_cast<double>(time - static_cast<std::int64_t>(block.clock));
    };
    const double base = lineAt(blocks.front().asked, blocks.front());
    double area = 0.0;
    for (std::size_t next = 1; next < blocks.size(); ++next)
    {
        const MixedBlock& block = blocks[next - 1];
        const double middle = (lineAt(block.asked, block) + lineAt(blocks[next].asked, block)) / 2.0 - base;
        area += middle * static_cast<double>(blocks[next].asked - block.asked);
    }
    const auto length = static_cast<double>(blocks.back().asked - blocks.front().asked);
    return length > 0.0 ? base + area / length : base;
}
