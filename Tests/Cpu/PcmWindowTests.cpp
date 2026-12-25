#include "PcmWindowTests.h"

#include "MixerTestSupport.h"
#include "Stream/PcmWindow.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <random>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <vector>

using namespace PhantomAudio;

namespace
{
    constexpr std::uint32_t Rate = 48'000;
    constexpr std::uint32_t Channels = 2;

    int failureCount = 0;

    void Check(const bool condition, const std::string_view description)
    {
        if (!condition)
        {
            ++failureCount;
            std::cerr << "FAILED: " << description << '\n';
        }
    }

    // A sample that says where it is from: never 0, and exact as a float.
    float SampleAt(const std::uint64_t frame, const std::uint32_t channel)
    {
        constexpr std::uint64_t Values = 8'000'000;
        return static_cast<float>((frame * Channels + channel) % Values + 1);
    }

    // A source whose frames from `loaded` on are not decoded yet.
    class LongSource
    {
    public:
        std::atomic<std::uint64_t> loaded{~std::uint64_t{0}};

        std::size_t Read(const std::uint64_t frame, const std::span<float> samples) const
        {
            const std::uint64_t end = std::min<std::uint64_t>(loaded.load(), frame + samples.size() / Channels);
            std::size_t given = 0;
            for (std::uint64_t at = frame; at < end; ++at, ++given)
                for (std::uint32_t channel = 0; channel < Channels; ++channel)
                    samples[given * Channels + channel] = SampleAt(at, channel);
            return given;
        }
    };

    void Supply(PcmWindow& window, const LongSource& source)
    {
        window.Fill(window.Target().frame, [&](const std::uint64_t frame, const std::span<float> samples) {
            return source.Read(frame, samples);
        });
    }

    struct Found
    {
        std::size_t frames{};
        // Every sample is the source's; and is it, or silence.
        bool exact{true};
        bool exactOrSilent{true};
    };
    Found ReadAt(PcmWindow& window, const std::uint64_t frame, const std::size_t frames)
    {
        static thread_local std::vector<float> scratch;
        scratch.assign(frames * Channels, -5.0F);
        const std::span<const float> read = window.Read(frame, frames, scratch);
        Found found{read.size() / Channels};
        for (std::size_t sample = 0; sample < read.size(); ++sample)
        {
            const float expected = SampleAt(frame + sample / Channels, static_cast<std::uint32_t>(sample % Channels));
            found.exact = found.exact && read[sample] == expected;
            found.exactOrSilent = found.exactOrSilent && (read[sample] == expected || read[sample] == 0.0F);
        }
        return found;
    }
    bool IsWhole(const Found& found, const std::size_t frames) { return found.exact && found.frames == frames; }

    constexpr std::size_t Page = PcmWindow::PageFrames;
    constexpr std::size_t Block = 480;

    void TestReading()
    {
        const std::uint64_t frames = Page * 100 + 123;
        PcmWindow window({Channels, Rate, frames});
        const LongSource source;
        const std::uint64_t place = Page * 40 + 77;
        window.Aim(place);
        Check(!window.IsAimThere(), "nothing is there before the supply looked");
        Supply(window, source);
        Check(window.IsAimThere(), "one turn of the supply fills the aimed place");
        Check(IsWhole(ReadAt(window, place, Block), Block), "what is read is the source");
        Check(IsWhole(ReadAt(window, place + Page - 100, Page), Page), "a read across pages is the source");
        Check(IsWhole(ReadAt(window, place - 48, Block), Block), "a little before the place is there too");
        Check(window.Gaps() == 0, "nothing was missing");

        window.Aim(place + 5);
        Check(window.IsAimThere(), "an aim into the page that waits already is there at once");

        const std::uint64_t last = frames - 200;
        window.Aim(last);
        Check(!window.IsAimThere(), "another place is not there before the supply looked");
        Supply(window, source);
        Check(window.IsAimThere(), "the end of the source needs no pages after it");
        Check(IsWhole(ReadAt(window, last, Block), 200), "a read at the end gives the frames up to it");
        Check(ReadAt(window, frames, Block).frames == 0 && window.Gaps() == 0, "after the end nothing is missing");
    }

    void TestFollowing()
    {
        PcmWindow window({Channels, Rate, Rate * 600});
        const LongSource source;
        window.Aim(0);
        Supply(window, source);
        window.Started();
        Check(window.IsAhead(Rate), "before the first read nothing is awaited");
        std::uint64_t frame = 0;
        bool whole = true;
        // Twenty seconds, the supply's turn coming every tenth block.
        for (int block = 0; block < 2000; ++block, frame += Block)
        {
            whole = whole && IsWhole(ReadAt(window, frame, Block), Block);
            if (block % 10 == 0)
                Supply(window, source);
        }
        Check(whole && window.Gaps() == 0, "the window follows what is read");
        Check(window.IsAhead(Rate) && !window.IsAhead(Rate * 10), "it holds a second ahead, not ten");

        // The place where the next sound starts is behind the one that still fades out.
        const std::uint64_t behind = frame - Rate;
        window.Aim(behind);
        static_cast<void>(ReadAt(window, frame, 64));
        Supply(window, source);
        static_cast<void>(ReadAt(window, frame + 64, 64));
        window.Started();
        // Its last reads can still come after the start was sent, and are missed by nobody.
        static_cast<void>(ReadAt(window, frame + 128, 64));
        static_cast<void>(ReadAt(window, frame + 192, Rate * 2));
        Supply(window, source);
        Check(IsWhole(ReadAt(window, behind, Block), Block), "a cut sound does not move the window from an aimed place");
        Check(window.Gaps() == 0, "what a cut sound lacks is no gap");
        Supply(window, source);
        Check(window.Target().frame == behind && window.Target().read, "the window follows the new sound");

        // A start whose clock had passed begins past its place.
        window.Aim(Rate * 100);
        Supply(window, source);
        window.Started();
        Check(IsWhole(ReadAt(window, Rate * 101, Block), Block), "a late start is still inside the window");
        Check(window.Target().frame == Rate * 101, "the window follows a late start");
    }

    void TestGaps()
    {
        PcmWindow window({Channels, Rate, Rate * 600});
        LongSource source;
        source.loaded = Page * 6 + 100;
        window.Aim(0);
        Supply(window, source);
        window.Started();
        Check(IsWhole(ReadAt(window, Page * 6 - Block, Block), Block), "whole pages are given");
        const Found short1 = ReadAt(window, Page * 6 - 100, Block);
        Check(short1.exact && short1.frames == 100, "a read into what is not decoded gives the frames before it");
        static_cast<void>(ReadAt(window, Page * 6 + 380, Block));
        static_cast<void>(ReadAt(window, Page * 6 + 860, Block));
        Check(window.Gaps() == 1, "one stretch of silence is one gap, however many reads it takes");
        source.loaded = ~std::uint64_t{0};
        Supply(window, source);
        Check(IsWhole(ReadAt(window, Page * 6 + 1340, Block), Block), "decoded frames end the gap");

        // An unannounced jump, as skipped frames make: inside the window nothing is missing.
        const std::uint64_t inside = Page * 6 + 1340 + Rate * 155 / 1000;
        Check(IsWhole(ReadAt(window, inside, Block), Block) && window.Gaps() == 1, "155 ms on is inside the window");
        Check(ReadAt(window, Rate * 300, Block).frames == 0 && window.Gaps() == 2, "minutes on is not");
        Supply(window, source);
        Check(IsWhole(ReadAt(window, Rate * 300 + Block, Block), Block), "one turn of the supply later it is");
        window.Close("first");
        window.Close("second");
        Check(window.WhyClosed() == "first", "the first reason for closing stays");
    }

    // The mixer's thread reads on, jumps and restarts while the supply writes: no sample is ever another place's.
    void TestTwoThreads()
    {
        PcmWindow window({Channels, Rate, Rate * 3600}, 0.2);
        const LongSource source;
        std::atomic<bool> wrong{};
        std::atomic<std::uint64_t> reads{}, whole{}, heapUses{};
        std::jthread supply([&](const std::stop_token& stop) {
            while (!stop.stop_requested())
                Supply(window, source);
        });
        std::jthread mixer([&](const std::stop_token& stop) {
            std::mt19937_64 random(7);
            std::vector<float> scratch(Block * Channels);
            std::uint64_t frame = 0;
            while (!stop.stop_requested())
            {
                // Short jumps make pages change slots right under the reads.
                if (random() % 8 == 0)
                    frame = random() % (Page * 64);
                {
                    const AllocationWatch watch;
                    static_cast<void>(window.Read(frame, Block, scratch));
                    heapUses += watch.Count();
                }
                const Found found = ReadAt(window, frame, Block);
                wrong = wrong || !found.exactOrSilent;
                whole += IsWhole(found, Block) ? 1 : 0;
                ++reads;
                frame += Block;
            }
        });
        // The program's thread aims and starts all the while.
        std::mt19937 random(11);
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::uint64_t aims = 0;
        while (std::chrono::steady_clock::now() < end)
        {
            window.Aim(random() % (Page * 64));
            static_cast<void>(window.IsAimThere());
            if (random() % 4 != 0)
                window.Started();
            ++aims;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        mixer.request_stop();
        mixer.join();
        supply.request_stop();
        supply.join();
        std::cout << "PCM window: " << reads << " reads (" << whole << " whole) during " << aims << " aims\n";
        Check(!wrong, "a read never gives another place's samples");
        Check(whole > 0 && whole < reads, "the threads met: some reads found everything and some did not");
        Check(heapUses == 0, "a read asks nothing of the heap");
    }

    // Silence after the mixer skipped `skipped` frames of a sound at the pace of real time, in frames. Nobody wakes the
    // supply: it finds the new place by itself, and one turn that began after the skip is enough. That is told by the
    // turns and not by the time they took, for a busy PC lets either thread wait.
    // `skipBlock`: the blocks of 10 ms played before the skip.
    std::size_t SilenceAfterSkip(const std::uint64_t skipped, const int skipBlock = 20)
    {
        constexpr int BlocksAfter = 40;
        PcmWindow window({Channels, Rate, Rate * 600});
        const LongSource source;
        // The turns that began, and the number of the last one that ended.
        std::atomic<std::uint64_t> begun{}, ended{};
        std::jthread supply([&](const std::stop_token& stop) {
            while (!stop.stop_requested())
            {
                const std::uint64_t turn = ++begun;
                Supply(window, source);
                ended = turn;
                window.WaitForTurn(stop);
            }
        });
        window.Aim(0);
        while (!window.IsAimThere())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        MixerRig rig(Rate);
        Check(std::holds_alternative<VoiceId>(rig.mixer.StartVoice({.source = &window})), "the voice starts");
        window.Started();
        const auto silenceIn = [&](const std::uint64_t skip) {
            const std::span<const float> mixed = rig.Render(Block, skip);
            // The whole mix fades in after a skip; its first frame is 0.
            std::size_t silence = 0;
            for (std::size_t frame = 1; frame < Block; ++frame)
                silence += mixed[frame * Channels] == 0.0F ? 1 : 0;
            return silence;
        };
        auto due = std::chrono::steady_clock::now();
        const auto waitForBlock = [&] {
            due += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(due);
        };
        for (int block = 0; block < skipBlock; ++block)
        {
            static_cast<void>(silenceIn(0));
            waitForBlock();
        }
        std::size_t silent = silenceIn(skipped);
        const std::uint64_t before = begun;
        std::size_t late = 0;
        const auto mixOn = [&] {
            const bool caughtUp = ended > before;
            const std::size_t silence = silenceIn(0);
            silent += silence;
            late += caughtUp ? silence : 0;
        };
        for (int block = 1; block < BlocksAfter; ++block)
        {
            waitForBlock();
            mixOn();
        }
        // Far longer than any PC keeps a thread waiting: only a supply that never looks by itself takes it.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (ended <= before && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Check(ended > before, "the supply looks by itself where the mixer reads");
        mixOn();
        Check(late == 0, "one turn of the supply after a skip the sound is back");
        Check(rig.heapUses == 0, "mixing from a window asks nothing of the heap");
        Check((window.Gaps() != 0) == (silent != 0), "a gap is silence that is heard");
        return silent;
    }

    void TestSkips()
    {
        Check(SilenceAfterSkip(Rate * 155 / 1000) == 0, "after a standstill of 155 ms the sound goes on at once");
        Check(SilenceAfterSkip(Rate * 3 / 2) == 0, "after one and a half seconds too");
        // The skips come at other moments of the supply's turns, 30 ms apart.
        std::array<std::size_t, 8> silences{};
        for (int round = 0; round < static_cast<int>(silences.size()); ++round)
            silences[static_cast<std::size_t>(round)] = SilenceAfterSkip(Rate * (5 + round * 40), 20 + round * 3);
        std::ranges::sort(silences);
        const auto milliseconds = [](const std::size_t silence) { return static_cast<double>(silence) * 1000.0 / Rate; };
        const double middle = milliseconds(silences[silences.size() / 2]);
        std::cout << "PCM window: after a skip out of the window " << milliseconds(silences.front()) << " to "
                  << milliseconds(silences.back()) << " ms are silent, " << middle << " in the middle\n";
        Check(silences.front() > 0, "what is out of the window is silent at first");
        // How often the supply looks. The middle of the rounds tells it: a busy PC makes a few of them wait longer.
        Check(middle <= 100.0, "the supply looks often enough where the mixer reads");
    }
}

int TestPcmWindow()
{
    failureCount = 0;
    TestReading();
    TestFollowing();
    TestGaps();
    TestTwoThreads();
    TestSkips();
    if (failureCount == 0)
        std::cout << "PCM window: passed.\n";
    return failureCount == 0 ? 0 : 1;
}
