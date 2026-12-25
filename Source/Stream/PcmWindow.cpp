#include "Stream/PcmWindow.h"

#include "Support/ContractFailure.h"

#include <chrono>
#include <cmath>
#include <thread>
#include <utility>


namespace PhantomAudio
{
namespace
{
    // How often the supply looks where the mixer reads: a jump the program did not announce waits this long at most.
    constexpr std::chrono::milliseconds Turn{10};
    // A window for tests is no shorter than what a start needs, the page behind and one to write.
    constexpr std::uint64_t FewestSlots = 6;
    // The sound that a start replaces is read a few times more while it fades out. After more reads than that a start is
    // taken to have begun far past its frame, because its clock had long passed.
    constexpr int MostOtherReads = 16;
    // Waiting for a read that runs: they take microseconds, unless the mixer's thread was stopped in one.
    constexpr std::chrono::microseconds ReadWait{50};
}

PcmWindow::PcmWindow(const PcmStreamFormat& format, const double seconds)
    : format_(format),
      slotCount_(std::max(FewestSlots, static_cast<std::uint64_t>(std::ceil(seconds * format.rate / PageFrames)) + 2)),
      samples_(std::make_unique_for_overwrite<float[]>(static_cast<std::size_t>(slotCount_) * PageFrames *
                                                       format.channels)),
      pages_(std::make_unique<std::atomic<std::uint64_t>[]>(static_cast<std::size_t>(slotCount_)))
{
    for (std::uint64_t slot = 0; slot < slotCount_; ++slot)
        pages_[static_cast<std::size_t>(slot)].store(NoPage, std::memory_order_relaxed);
}

std::uint64_t PcmWindow::PageCount() const noexcept
{
    return (format_.frames + PageFrames - 1) / PageFrames;
}

std::size_t PcmWindow::FramesOf(const std::uint64_t page) const noexcept
{
    return static_cast<std::size_t>(std::min<std::uint64_t>(PageFrames, format_.frames - page * PageFrames));
}

bool PcmWindow::Holds(const std::uint64_t firstPage, const std::uint64_t endPage) const noexcept
{
    for (std::uint64_t page = firstPage; page < std::min(endPage, PageCount()); ++page)
    {
        if (pages_[static_cast<std::size_t>(page % slotCount_)].load(std::memory_order_acquire) != page)
            return false;
    }
    return true;
}

void PcmWindow::Aim(const std::uint64_t frame)
{
    if (frame >= format_.frames)
        FailContract("a stream's window is aimed inside the stream");
    {
        const std::lock_guard lock(mutex_);
        const bool awaited = starts_.load(std::memory_order_relaxed) % 2 != 0;
        const bool samePlace = awaited && aimed_.seen && aimed_.frame / PageFrames == frame / PageFrames;
        aimed_ = Aimed{.frame = frame, .seen = samePlace};
        startFrame_.store(frame, std::memory_order_relaxed);
        starts_.fetch_add(awaited ? 2 : 1, std::memory_order_release);
        woken_ = true;
    }
    turn_.notify_all();
}

bool PcmWindow::IsAimThere()
{
    const std::lock_guard lock(mutex_);
    if (!aimed_.seen)
        return false;
    const std::uint64_t first = aimed_.frame / PageFrames;
    return Holds(first, first + ReadyPages);
}

void PcmWindow::Started()
{
    {
        const std::lock_guard lock(mutex_);
        starts_.fetch_add(1, std::memory_order_release);
        woken_ = true;
    }
    turn_.notify_all();
}

bool PcmWindow::IsFollowing() const noexcept
{
    const std::uint64_t start = starts_.load(std::memory_order_relaxed);
    return start % 2 == 0 && heardStart_.load(std::memory_order_acquire) == start;
}

bool PcmWindow::IsOfTheStart(const std::uint64_t frame, const std::uint64_t before) noexcept
{
    const std::uint64_t start = starts_.load(std::memory_order_acquire);
    if (heardStart_.load(std::memory_order_relaxed) == start)
        return true;
    if (std::exchange(seenStart_, start) != start)
        otherReads_ = 0;
    if (start % 2 != 0)
        return false;
    // It begins at its frame, a resampled one a little before. One whose clock had passed begins later, which is told
    // from the cut sound by not going on where that was read.
    const std::uint64_t place = startFrame_.load(std::memory_order_relaxed);
    const bool afterPlace = frame + PageFrames >= place;
    const bool atPlace = afterPlace && frame <= place + PageFrames;
    const bool goesOn = frame >= before && frame <= before + PageFrames;
    const bool isLateStart = afterPlace && !goesOn;
    if (!atPlace && !isLateStart && ++otherReads_ <= MostOtherReads)
        return false;
    heardStart_.store(start, std::memory_order_release);
    return true;
}

bool PcmWindow::IsAhead(const std::uint64_t frames)
{
    {
        const std::lock_guard lock(mutex_);
        if (!IsFollowing())
            return true;
    }
    const std::uint64_t frame = readFrame_.load(std::memory_order_acquire);
    return Holds(frame / PageFrames, (frame + frames) / PageFrames + 1);
}

void PcmWindow::Wake()
{
    {
        const std::lock_guard lock(mutex_);
        woken_ = true;
    }
    turn_.notify_all();
}

void PcmWindow::Close(std::string reason)
{
    const std::lock_guard lock(mutex_);
    if (!closed_)
        closed_ = std::move(reason);
}

std::optional<std::string> PcmWindow::WhyClosed()
{
    const std::lock_guard lock(mutex_);
    return closed_;
}

PcmWindow::Place PcmWindow::Target()
{
    const std::lock_guard lock(mutex_);
    const bool following = IsFollowing();
    aimed_.seen = true;
    return {following ? readFrame_.load(std::memory_order_acquire) : aimed_.frame, following};
}

void PcmWindow::WaitForTurn(const std::stop_token& stop)
{
    std::unique_lock lock(mutex_);
    static_cast<void>(turn_.wait_for(lock, stop, Turn, [this] { return woken_; }));
    woken_ = false;
}

std::span<float> PcmWindow::Empty(const std::uint64_t page) noexcept
{
    const std::size_t slot = static_cast<std::size_t>(page % slotCount_);
    // In one order with the mixer's reads_ and its look at the slot: either it finds the page gone, or its read is seen
    // here and waited for.
    pages_[slot].store(NoPage, std::memory_order_seq_cst);
    const std::uint64_t running = reads_.load(std::memory_order_seq_cst);
    while (running % 2 != 0 && reads_.load(std::memory_order_seq_cst) == running)
        std::this_thread::sleep_for(ReadWait);
    return {samples_.get() + slot * PageFrames * format_.channels, FramesOf(page) * format_.channels};
}

std::span<const float> PcmWindow::Read(const std::uint64_t frame, const std::size_t frames,
                                       const std::span<float> scratch) noexcept
{
    if (frame >= format_.frames)
        return {};
    const std::size_t channels = format_.channels;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(frames, format_.frames - frame));
    const std::uint64_t before = readFrame_.exchange(frame, std::memory_order_relaxed);
    const bool ofTheStart = IsOfTheStart(frame, before);
    // Frames copied, up to the last page that was there.
    std::size_t given = 0;
    reads_.fetch_add(1, std::memory_order_seq_cst);
    for (std::size_t done = 0; done < count;)
    {
        const std::uint64_t at = frame + done;
        const std::uint64_t page = at / PageFrames;
        const auto offset = static_cast<std::size_t>(at % PageFrames);
        const std::size_t piece = std::min(PageFrames - offset, count - done);
        const std::size_t slot = static_cast<std::size_t>(page % slotCount_);
        if (pages_[slot].load(std::memory_order_seq_cst) == page)
        {
            // Pages that were missing before this one are silence.
            std::fill(scratch.data() + given * channels, scratch.data() + done * channels, 0.0F);
            const float* const held = samples_.get() + (slot * PageFrames + offset) * channels;
            std::copy_n(held, piece * channels, scratch.data() + done * channels);
            given = done + piece;
        }
        done += piece;
    }
    reads_.fetch_add(1, std::memory_order_seq_cst);

    // What a cut sound lacks is not missed.
    const bool starves = ofTheStart && given < count;
    if (starves && !starving_)
        gaps_.fetch_add(1, std::memory_order_relaxed);
    starving_ = starves;
    return scratch.first(given * channels);
}

} // namespace PhantomAudio
