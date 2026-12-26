#pragma once
// An output that asks for its blocks as a shared device does, and plays to nothing.

#include "Output/AudioOutput.h"
#include "Support/UniqueHandle.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <variant>
#include <vector>

// It takes a whole period (one block) at a time by a clock of its own, which runs as the system's does, and wakes its
// thread each time it did: the thread fills what is free, just what was taken. The first wake fills the whole buffer.
// (NoSound is woken by a coarse timer and gives whole blocks; that is not how a device wakes a mixer.)
class PeriodicOutput final : public PhantomAudio::IAudioOutput
{
public:
    ~PeriodicOutput() override { Close(); }

    [[nodiscard]] PhantomAudio::OutputKind Kind() const noexcept override { return PhantomAudio::OutputKind::Wasapi; }
    [[nodiscard]] std::variant<std::vector<PhantomAudio::AudioDeviceInfo>, std::string> Devices() override
    {
        return std::vector<PhantomAudio::AudioDeviceInfo>{};
    }

    [[nodiscard]] std::variant<PhantomAudio::AudioOutputStream, std::string> Open(const PhantomAudio::AudioOutputRequest& request) override
    {
        Close();
        rate_ = request.sampleRate.value_or(48000);
        const auto ownBlock = static_cast<std::uint32_t>(rate_ / OwnBlocksPerSecond);
        block_ = request.blockFrames != 0 ? request.blockFrames : ownBlock;
        // Long enough that a busy PC leaves no hole: a tenth of a second.
        buffer_ = std::max(block_ * LeastBlocks, static_cast<std::uint32_t>(rate_ / BuffersPerSecond));
        samples_.assign(static_cast<std::size_t>(block_) * PhantomAudio::AudioOutputChannels, 0.0F);
        return PhantomAudio::AudioOutputStream{.sampleRate = rate_,
                                               .blockFrames = block_,
                                               .bufferFrames = buffer_,
                                               .deviceIndex = std::nullopt,
                                               .ownClock = true,
                                               .ownBlockFrames = ownBlock,
                                               .blockLengths = PhantomAudio::AudioBlockLengths::Any()};
    }

    [[nodiscard]] std::optional<std::string> Start(PhantomAudio::IAudioOutputSource& source) override
    {
        Stop();
        stop_.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        timer_.Reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        if (samples_.empty() || !stop_ || !timer_)
            return "The periodic output could not start.";
        thread_ = std::thread([this, &source] { Run(source); });
        return std::nullopt;
    }

    [[nodiscard]] PhantomAudio::AudioOutputChanges Update() override { return {}; }

    void Stop() noexcept override
    {
        if (!thread_.joinable())
            return;
        SetEvent(stop_.Get());
        thread_.join();
    }

    void Close() noexcept override
    {
        Stop();
        samples_.clear();
    }

private:
    static constexpr int OwnBlocksPerSecond = 100;
    static constexpr int BuffersPerSecond = 10;
    static constexpr std::uint32_t LeastBlocks = 4;

    [[nodiscard]] static std::int64_t Now() noexcept
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    void Run(PhantomAudio::IAudioOutputSource& source) noexcept
    {
        static_cast<void>(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL));
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const std::int64_t start = Now();
        // Frames of the stream played by `ticks`, and frames given so far.
        const auto playedAt = [&](const std::int64_t ticks) { return (ticks - start) * rate_ / frequency.QuadPart; };
        std::int64_t given = 0;
        const std::array<HANDLE, 2> handles{stop_.Get(), timer_.Get()};
        do
        {
            const std::int64_t taken = playedAt(Now()) / block_ * block_;
            // The buffer ran out while the thread was held: that time was played as silence.
            std::int64_t skipped = std::max<std::int64_t>(playedAt(Now()) - given, 0);
            skipped = given == 0 ? 0 : skipped;
            given += skipped;
            while (given < taken + buffer_)
            {
                const std::int64_t asked = Now();
                PhantomAudio::AudioOutputBlock block;
                block.frames = static_cast<std::uint32_t>(std::min<std::int64_t>(block_, taken + buffer_ - given));
                block.samples = std::span<float>(samples_).first(static_cast<std::size_t>(block.frames) * PhantomAudio::AudioOutputChannels);
                block.performanceCounterTicks = asked;
                block.latencyFrames = static_cast<std::uint32_t>(std::max<std::int64_t>(given - playedAt(asked), 0));
                block.skippedFrames = static_cast<std::uint64_t>(skipped);
                skipped = 0;
                source.Render(block);
                given += block.frames;
            }
            // Relative times are negative, in units of 100 ns.
            constexpr std::int64_t UnitsPerSecond = 10'000'000;
            const std::int64_t next = start + (taken + block_) * frequency.QuadPart / rate_;
            LARGE_INTEGER due{};
            due.QuadPart = -std::max<std::int64_t>((next - Now()) * UnitsPerSecond / frequency.QuadPart, 1);
            SetWaitableTimer(timer_.Get(), &due, 0, nullptr, nullptr, FALSE);
        } while (WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE) != WAIT_OBJECT_0);
    }

    int rate_{};
    std::uint32_t block_{};
    std::uint32_t buffer_{};
    std::vector<float> samples_;
    PhantomAudio::UniqueHandle stop_;
    PhantomAudio::UniqueHandle timer_;
    std::thread thread_;
};
