#pragma once

// The few seconds of a long source that the mixer is about to read. A thread that may wait (the supply)
// copies them in; the mixer's thread reads them without a lock and never waits for the supply.

#include "Mixer/AudioMixer.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>


namespace PhantomAudio
{
struct PcmStreamFormat
{
    std::uint32_t channels{};
    std::uint32_t rate{};
    std::uint64_t frames{};
};

// Three threads use it, one each: the program's thread says where the next start will be, the supply fills, the mixer's
// thread reads. The window follows what is read; between Aim and Started it stays where the next start will be, and
// what is still being read elsewhere finds what is left. One voice reads it at a time.
//
// The window is made of pages. A page of the source always goes to the same slot, so a page is overwritten only by one
// a whole window away. The supply takes a page out of its slot, waits until no read that may have seen it is running,
// and only then writes there.
class PcmWindow final : public IMixerSource
{
public:
    static constexpr std::size_t PageFrames = 4096;
    // Seconds of the source a window holds, at the source's rate.
    static constexpr double WindowSeconds = 2.0;

    explicit PcmWindow(const PcmStreamFormat& format, double seconds = WindowSeconds);

    // ---- The program's thread ----

    // The next start reads from `frame` on, which is inside the source.
    void Aim(std::uint64_t frame);
    // Whether the first pages from the aimed frame on are in the window, and stay there until the start reads them.
    [[nodiscard]] bool IsAimThere();
    // The mixer has taken the start: from its first read on the window follows it.
    void Started();
    // Whether the window holds `frames` frames from the last read on; true as well when nothing follows an Aim yet.
    [[nodiscard]] bool IsAhead(std::uint64_t frames);
    // Has the supply look now instead of at its next turn.
    void Wake();

    // ---- Supply thread ----

    struct Place
    {
        std::uint64_t frame{};
        // The mixer reads there; otherwise a start is awaited there.
        bool read{};
    };
    // Where the window should be now.
    [[nodiscard]] Place Target();
    // Copies the pages around `target` that are missing. `read(frame, samples)` copies what the source has there and
    // returns how many frames; a page it cannot give whole is asked for again the next time.
    template <class CopyFrames>
    void Fill(std::uint64_t target, CopyFrames&& read);
    // Waits for a Wake, an Aim or a Started, at most until the next turn.
    void WaitForTurn(const std::stop_token& stop);

    // ---- Any thread ----

    // Nothing fills the window any more, and why; it keeps what it holds. The first reason stays.
    void Close(std::string reason);
    [[nodiscard]] std::optional<std::string> WhyClosed();
    // Times the mixer found less than it needed and played silence.
    [[nodiscard]] std::uint64_t Gaps() const noexcept { return gaps_.load(std::memory_order_relaxed); }

    // ---- Mixer's thread ----

    [[nodiscard]] std::uint32_t Channels() const noexcept override { return format_.channels; }
    [[nodiscard]] std::uint32_t SampleRate() const noexcept override { return format_.rate; }
    [[nodiscard]] std::uint64_t Frames() const noexcept override { return format_.frames; }
    [[nodiscard]] std::span<const float> Read(
        std::uint64_t frame, std::size_t frames, std::span<float> scratch) noexcept override;

private:
    // Pages needed after an aimed frame before it can start: a third of a second at 48 kHz.
    static constexpr std::uint64_t ReadyPages = 4;
    static constexpr std::uint64_t NoPage = ~std::uint64_t{0};

    struct Aimed
    {
        std::uint64_t frame{};
        // The supply fills for it now. Until then it may still overwrite the frame's pages for the place before.
        bool seen{};
    };

    // Call it with mutex_ held. Whether what is read belongs to the last start, which the window follows then.
    [[nodiscard]] bool IsFollowing() const noexcept;
    // The mixer's thread: whether a read from `frame` belongs to the last start. `before` is where the read before it
    // began.
    [[nodiscard]] bool IsOfTheStart(std::uint64_t frame, std::uint64_t before) noexcept;
    [[nodiscard]] std::uint64_t PageCount() const noexcept;
    [[nodiscard]] std::size_t FramesOf(std::uint64_t page) const noexcept;
    [[nodiscard]] bool Holds(std::uint64_t firstPage, std::uint64_t endPage) const noexcept;
    // Takes the slot for `page` away from the mixer's thread. Returns the page's room.
    [[nodiscard]] std::span<float> Empty(std::uint64_t page) noexcept;

    const PcmStreamFormat format_;
    const std::uint64_t slotCount_;
    // slotCount_ pages of samples.
    const std::unique_ptr<float[]> samples_;
    // The page in each slot; NoPage while the supply writes there. Only the supply changes it.
    const std::unique_ptr<std::atomic<std::uint64_t>[]> pages_;

    // Where the last read began; written before reads_ says that it runs.
    std::atomic<std::uint64_t> readFrame_{};
    // Odd while a read is running. Only the mixer's thread changes it.
    std::atomic<std::uint64_t> reads_{};
    // Aim and Started each add one: odd while a start is awaited, even from when the mixer has taken it.
    std::atomic<std::uint64_t> starts_{};
    // Where that start is; written before starts_.
    std::atomic<std::uint64_t> startFrame_{};
    // The starts_ whose sound is read now. Only the mixer's thread writes it.
    std::atomic<std::uint64_t> heardStart_{};
    // The mixer's thread only: the starts_ it saw last, and its reads since then that were not of that start.
    std::uint64_t seenStart_{};
    int otherReads_{};
    // The last read found less than it needed. The mixer's thread only.
    bool starving_{};
    std::atomic<std::uint64_t> gaps_{};

    // Guards everything below it, between the program's thread and the supply; the mixer's thread never takes it.
    std::mutex mutex_;
    std::condition_variable_any turn_;
    Aimed aimed_;
    bool woken_{};
    std::optional<std::string> closed_;
};

template <class CopyFrames>
void PcmWindow::Fill(const std::uint64_t target, CopyFrames&& read)
{
    const std::uint64_t first = target / PageFrames;
    const auto load = [&](const std::uint64_t page) {
        if (pages_[static_cast<std::size_t>(page % slotCount_)].load(std::memory_order_relaxed) == page)
            return true;
        const std::span<float> room = Empty(page);
        const std::size_t wanted = room.size() / format_.channels;
        if (read(page * PageFrames, room) != wanted)
            return false;
        pages_[static_cast<std::size_t>(page % slotCount_)].store(page, std::memory_order_release);
        return true;
    };
    // One slot is for the page behind.
    const std::uint64_t end = std::min(first + slotCount_ - 1, PageCount());
    for (std::uint64_t page = first; page < end && load(page);)
        ++page;
    // A resumed voice goes back a little, and a resampled one reads a little before its place. Without it they lack only
    // that little.
    if (first > 0)
        static_cast<void>(load(first - 1));
}

} // namespace PhantomAudio
