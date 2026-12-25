// Streams as a program uses them: through PhantomAudio.h alone, with a pretended decoder behind PcmStream's functions.
// Offline mixes on this thread, NoSound in real time on its own; nothing is heard.
#include "PhantomAudio.h"

#include "TestTable.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace PhantomAudio;

namespace
{
    using Clock = std::chrono::steady_clock;
    constexpr std::uint32_t Rate = 48000;
    constexpr std::uint32_t Channels = 2;
    constexpr std::uint32_t Block = 256;
    // Frames the mixer takes to bring a resumed voice back.
    constexpr std::size_t RampFrames = 64;

    double MillisecondsSince(const Clock::time_point begin)
    {
        return std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    }

    // A sample that says where it is from: never 0, and exact as a float.
    float SampleAt(const std::uint64_t frame, const std::uint32_t channel)
    {
        constexpr std::uint64_t Values = 8'000'000;
        return static_cast<float>((frame * Channels + channel) % Values + 1);
    }

    // A decoder that keeps a stretch of its file from a little before the last place on, behind a lock. A place outside
    // it takes a while.
    class Decoder
    {
    public:
        explicit Decoder(const std::uint64_t frames) : frames_(frames) {}

        [[nodiscard]] PcmStream Stream() noexcept
        {
            return {.frames = frames_,
                    .channels = Channels,
                    .sampleRate = Rate,
                    .prepare = [](void* const self, const std::uint64_t frame) noexcept { return static_cast<Decoder*>(self)->Prepare(frame); },
                    .read = [](void* const self, const std::uint64_t frame, float* const samples, const std::uint32_t count) noexcept {
                        return static_cast<Decoder*>(self)->Read(frame, samples, count);
                    },
                    .release = [](void* const self) noexcept { static_cast<Decoder*>(self)->Release(); },
                    .owner = this};
        }

        std::atomic<bool> broken{};
        std::atomic<bool> stalled{};
        std::atomic<int> jumps{};
        std::atomic<int> releases{};
        std::atomic<bool> calledAfterRelease{};
        // Asked for a frame the stream does not have: a decoder that copies from an array would read past its end.
        std::atomic<bool> askedOutside{};
        std::thread::id releasedOn{};

    private:
        static constexpr std::uint64_t Held = Rate * std::uint64_t{20};
        static constexpr std::uint64_t Behind = Rate * std::uint64_t{5};

        Readiness Prepare(const std::uint64_t frame) noexcept
        {
            calledAfterRelease = calledAfterRelease || releases != 0;
            askedOutside = askedOutside || frame >= frames_;
            if (broken)
                return Readiness::Failed;
            if (stalled)
                return Readiness::Waiting;
            const std::scoped_lock lock(mutex_);
            if (frame < first_ || frame + Rate > first_ + Held)
            {
                // The first call after a jump says that it takes a while; the decoding is done by the next.
                const bool goesOn = frame >= first_ && frame <= first_ + Held;
                first_ = frame > Behind ? frame - Behind : 0;
                jumps += goesOn ? 0 : 1;
                return goesOn ? Readiness::Ready : Readiness::Waiting;
            }
            return Readiness::Ready;
        }
        std::uint32_t Read(const std::uint64_t frame, float* const samples, const std::uint32_t count) noexcept
        {
            calledAfterRelease = calledAfterRelease || releases != 0;
            askedOutside = askedOutside || frame >= frames_ || count > frames_ - frame;
            const std::scoped_lock lock(mutex_);
            if (stalled || frame < first_)
                return 0;
            const std::uint64_t end = std::min({frame + count, first_ + Held, frames_});
            std::uint32_t given = 0;
            for (std::uint64_t at = frame; at < end; ++at, ++given)
                for (std::uint32_t channel = 0; channel < Channels; ++channel)
                    samples[static_cast<std::size_t>(given) * Channels + channel] = SampleAt(at, channel);
            return given;
        }
        void Release() noexcept
        {
            releasedOn = std::this_thread::get_id();
            ++releases;
        }

        const std::uint64_t frames_;
        std::mutex mutex_;
        std::uint64_t first_{};
    };

    struct Mixed
    {
        std::vector<float> samples;
    };
    void Record(void* const context, const BlockInfo& block) noexcept
    {
        std::vector<float>& all = static_cast<Mixed*>(context)->samples;
        all.insert(all.end(), block.samples, block.samples + static_cast<std::size_t>(block.frames) * block.channels);
    }

    // The System is declared after what its functions point at, so it ends first.
    struct Rig
    {
        Checks& checks;
        Mixed mixed;
        std::unique_ptr<Decoder> decoder;
        System system;
        SoundId sound;

        Rig(Checks& check, const OutputKind output, const std::uint64_t frames, const Limits& limits = {})
            : checks(check), decoder(std::make_unique<Decoder>(frames))
        {
            Config config;
            config.output = output;
            config.sampleRate = static_cast<int>(Rate);
            config.blockFrames = Block;
            config.limits = limits;
            if (output == OutputKind::Offline)
            {
                config.observer = &Record;
                config.observerContext = &mixed;
            }
            check(system.Start(config).failure == nullptr, "the System starts");
            const Made<SoundId> made = system.CreateStream(decoder->Stream());
            check(made.failure == nullptr, "the stream is made");
            sound = made.id;
        }
        ~Rig()
        {
            system.Shutdown();
            checks(!decoder->askedOutside, "the program is asked for no frame its stream does not have");
        }
        Rig(const Rig&) = delete;
        Rig& operator=(const Rig&) = delete;

        // Updates until the voice's place is there.
        bool WaitFor(const VoiceId voice)
        {
            const Clock::time_point begin = Clock::now();
            while (system.VoiceReadiness(voice) == Readiness::Waiting)
            {
                if (MillisecondsSince(begin) > 5000.0)
                    return false;
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
                system.Update();
            }
            return system.VoiceReadiness(voice) == Readiness::Ready;
        }
        std::string Records()
        {
            std::string all;
            system.TakeRecords([](void* const context, const char* const record) { *static_cast<std::string*>(context) += record; }, &all);
            return all;
        }
        bool RanOut() { return Records().find("ran out") != std::string::npos; }
    };

    // Whether the mix from `at` on (a frame) is the sound from `frame` on.
    bool IsSound(const std::vector<float>& mix, const std::size_t at, const std::uint64_t frame, const std::size_t frames)
    {
        if (mix.size() < (at + frames) * Channels)
            return false;
        for (std::size_t sample = 0; sample < frames * Channels; ++sample)
        {
            if (mix[at * Channels + sample] != SampleAt(frame + sample / Channels, static_cast<std::uint32_t>(sample % Channels)))
                return false;
        }
        return true;
    }

    void PlaysWhole(Checks& check, const float pitch)
    {
        constexpr std::uint64_t Frames = Rate * std::uint64_t{90} + 1234;
        Rig rig(check, OutputKind::Offline, Frames);
        const Made<VoiceId> voice = rig.system.Play(rig.sound, VoiceStart{.pitch = pitch});
        check(voice.failure == nullptr && rig.WaitFor(voice.id), "a stream plays from its start");
        const Clock::time_point begin = Clock::now();
        while (rig.system.IsPlaying(voice.id))
            rig.system.Update();
        std::cout << "  a stream of 90 s at pitch " << pitch << " mixed in " << MillisecondsSince(begin) << " ms\n";
        if (pitch == 1.0F)
        {
            const auto& mix = rig.mixed.samples;
            const auto first = std::ranges::find_if(mix, [](const float sample) { return sample != 0.0F; });
            const std::size_t at = static_cast<std::size_t>(first - mix.begin()) / Channels;
            // The start fades in when it was waited for.
            check(IsSound(mix, at + RampFrames, RampFrames, static_cast<std::size_t>(Frames) - RampFrames), "every sample is the stream's, however fast it is mixed");
        }
        rig.system.ReleaseSound(rig.sound);
        check(!rig.RanOut(), "mixing faster than time runs out of nothing");
    }

    void StartsAnywhere(Checks& check)
    {
        constexpr std::uint64_t Frames = Rate * std::uint64_t{600};
        Rig rig(check, OutputKind::Offline, Frames);
        std::mt19937_64 random(5);
        VoiceId voice = rig.system.Play(rig.sound, VoiceStart{}).id;
        std::uint64_t place = 0;
        bool exact = true;
        double longest = 0.0;
        for (int round = 0; round < 300; ++round)
        {
            const std::array<std::uint64_t, 3> places{std::min(place + random() % Rate, Frames - Rate), 0, random() % (Frames - Rate)};
            place = places[static_cast<std::size_t>(round % 3)];
            // A second request replaces one that still waits.
            if (round % 5 == 0)
                voice = rig.system.Restart(voice, VoiceStart{.startFrame = random() % (Frames - Rate)}).id;
            const bool paused = round % 2 != 0;
            const Made<VoiceId> started = rig.system.Restart(voice, VoiceStart{.paused = paused, .startFrame = place});
            check(started.failure == nullptr, "a restart is accepted");
            voice = started.id;
            const Clock::time_point begin = Clock::now();
            check(rig.WaitFor(voice), "a place is ready after a while");
            longest = std::max(longest, MillisecondsSince(begin));
            if (paused)
                check(rig.system.SetPaused(voice, false).failure == nullptr, "a paused start is resumed");
            rig.mixed.samples.clear();
            for (int block = 0; block < 40; ++block)
                rig.system.Update();
            // The voice was let go in the last Update of the wait or in the first one here.
            const auto& mix = rig.mixed.samples;
            const bool now = IsSound(mix, RampFrames, place + RampFrames, 30 * Block);
            const bool blockAgo = IsSound(mix, 0, place + Block, 30 * Block);
            exact = exact && (now || blockAgo);
        }
        check(exact, "each start is the stream from exactly its place");
        std::cout << "  300 restarts, the longest wait " << longest << " ms, " << rig.decoder->jumps << " outside what was decoded\n";
        rig.system.ReleaseSound(rig.sound);
        check(!rig.RanOut(), "restarts run out of nothing");
    }

    void WaitsAndGivesWay(Checks& check)
    {
        Rig rig(check, OutputKind::Offline, Rate * std::uint64_t{600});
        constexpr std::uint64_t Place = Rate * std::uint64_t{300};
        const VoiceId voice = rig.system.Play(rig.sound, VoiceStart{.paused = true, .startFrame = Place}).id;
        check(rig.system.VoiceReadiness(voice) == Readiness::Waiting, "a place that is not decoded is waited for");
        check(rig.system.IsPlaying(voice), "a voice that waits is not over");
        const std::uint64_t clock = rig.system.Clock() + Rate;
        const bool taken = rig.system.SetVolume(voice, 0.5F).failure == nullptr && rig.system.SetPaused(voice, false).failure == nullptr;
        check(taken && rig.system.SetDelay(voice, clock, NoClock).failure == nullptr, "a voice that waits takes changes");
        check(rig.WaitFor(voice), "the place is there in the end");
        const std::uint64_t mixedTo = rig.system.Clock();
        rig.mixed.samples.clear();
        while (rig.system.Clock() < clock + 4096)
            rig.system.Update();
        const std::size_t at = static_cast<std::size_t>(clock - mixedTo) * Channels;
        bool same = rig.mixed.samples[at - 1] == 0.0F;
        for (std::size_t frame = RampFrames; frame < 4096; ++frame)
            same = same && rig.mixed.samples[at + frame * Channels] == SampleAt(Place + frame, 0) * 0.5F;
        check(same, "the start comes at its clock with the volume set while it waited");

        const VoiceId second = rig.system.Play(rig.sound, VoiceStart{}).id;
        check(rig.WaitFor(second), "another voice of the stream starts");
        rig.system.Update();
        rig.system.Update();
        check(!rig.system.IsPlaying(voice) && rig.system.IsPlaying(second), "it ends the one before");

        const VoiceId third = rig.system.Play(rig.sound, VoiceStart{}).id;
        const Made<VoiceId> back = rig.system.Restart(second, VoiceStart{.startFrame = Rate});
        check(back.failure == nullptr && rig.WaitFor(back.id), "the one before starts over while it fades out");
        rig.system.Update();
        rig.system.Update();
        check(!rig.system.IsPlaying(third) && rig.system.IsPlaying(back.id), "then the other one ends: a stream has one voice");
        rig.mixed.samples.clear();
        for (int block = 0; block < 1000; ++block)
            rig.system.Update();
        const auto from = static_cast<std::uint64_t>(std::max(rig.mixed.samples.front(), 1.0F) - 1.0F) / Channels;
        check(from > Rate && IsSound(rig.mixed.samples, 0, from, Block * std::size_t{1000}), "and this one is whole");
    }

    void Fails(Checks& check)
    {
        Rig rig(check, OutputKind::Offline, Rate * std::uint64_t{600});
        const VoiceId voice = rig.system.Play(rig.sound, VoiceStart{}).id;
        check(rig.WaitFor(voice), "the stream plays before it fails");
        rig.decoder->broken = true;
        const Clock::time_point begin = Clock::now();
        while (rig.system.VoiceReadiness(voice) != Readiness::Failed && MillisecondsSince(begin) < 5000.0)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        check(rig.system.VoiceReadiness(voice) == Readiness::Failed, "a stream that fails says so");
        for (int block = 0; block < 1000; ++block)
            rig.system.Update();
        check(rig.system.IsPlaying(voice), "its voice goes on in silence, and Offline does not wait for it");
        const Made<SoundId> refused = rig.system.CreateStream(PcmStream{.frames = 1, .channels = 1, .sampleRate = Rate});
        check(refused.failure != nullptr, "a stream without its functions is refused");
    }

    void FailsWhileItWaits(Checks& check)
    {
        constexpr std::uint64_t Frames = Rate * std::uint64_t{600};
        Rig rig(check, OutputKind::Offline, Frames);
        const VoiceId voice = rig.system.Play(rig.sound, VoiceStart{.startFrame = Frames - Rate}).id;
        check(rig.system.VoiceReadiness(voice) == Readiness::Waiting, "the start waits");
        rig.decoder->broken = true;
        check(!rig.WaitFor(voice) && rig.system.VoiceReadiness(voice) == Readiness::Failed, "the stream fails meanwhile");
        // A second of the stream was left, and a little for the start to be let go.
        for (std::uint32_t frame = 0; frame < Rate + Block * 4; frame += Block)
            rig.system.Update();
        check(!rig.system.IsPlaying(voice), "its voice goes on in silence and ends where the stream does");
        const VoiceId next = rig.system.Play(rig.sound, VoiceStart{.startFrame = Frames - Rate}).id;
        check(rig.system.VoiceReadiness(next) == Readiness::Failed, "another start on it has failed from the first");
        for (std::uint32_t frame = 0; frame < Rate + Block * 4; frame += Block)
            rig.system.Update();
        check(!rig.system.IsPlaying(next), "and is over in time too");
    }

    // The ways a start is refused, each done to the voice of a stream.
    struct Refusal
    {
        std::string_view name;
        VoiceStart start;
        bool fillQueue{};
    };
    std::vector<Refusal> Refusals(const std::uint64_t frames)
    {
        constexpr float NoNumber = std::numeric_limits<float>::quiet_NaN();
        return {{"at the end", VoiceStart{.startFrame = frames}},
                {"just past the end", VoiceStart{.startFrame = frames + 4096}},
                {"far past the end", VoiceStart{.startFrame = frames * 5}},
                {"at no frame at all", VoiceStart{.startFrame = ~std::uint64_t{0}}},
                {"with a volume that is no number", VoiceStart{.volume = NoNumber, .startFrame = Rate}},
                {"with a pitch of 0", VoiceStart{.pitch = 0.0F, .startFrame = Rate}},
                {"on a bus that is gone", VoiceStart{.bus = BusId{5, 5}, .startFrame = Rate}},
                {"with the command queue full", VoiceStart{.startFrame = Rate}, true}};
    }
    // Asks for the refused start, through Play or Restart.
    bool IsRefused(Rig& rig, const VoiceId voice, const Refusal& refusal, const bool restart)
    {
        if (refusal.fillQueue)
        {
            while (rig.system.SetVolume(voice, 1.0F).failure == nullptr)
            {
            }
        }
        const Made<VoiceId> made = restart ? rig.system.Restart(voice, refusal.start) : rig.system.Play(rig.sound, refusal.start);
        // Time for the supply to do what it should not have been told to.
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        return made.failure != nullptr;
    }

    void ARefusalChangesNothing(Checks& check)
    {
        constexpr std::uint64_t Frames = Rate * std::uint64_t{80} + 1234;
        // Decoded only after a wait, and small enough that a sample says its frame.
        constexpr std::uint64_t Place = Rate * std::uint64_t{60};
        // Longer than the library's two seconds.
        constexpr std::size_t After = Rate * std::size_t{5};
        for (const bool restart : {true, false})
        {
            for (const Refusal& refusal : Refusals(Frames))
            {
                const std::string name = std::string(restart ? " (a restart " : " (a play ") + std::string(refusal.name) + ")";
                {
                    Rig rig(check, OutputKind::Offline, Frames);
                    const VoiceId voice = rig.system.Play(rig.sound, VoiceStart{.startFrame = Place}).id;
                    check(rig.WaitFor(voice), "the stream plays");
                    for (int block = 0; block < 100; ++block)
                        rig.system.Update();
                    rig.mixed.samples.clear();
                    check(IsRefused(rig, voice, refusal, restart), "the start is refused" + name);
                    while (rig.mixed.samples.size() < After * Channels)
                        rig.system.Update();
                    const auto from = static_cast<std::uint64_t>(std::max(rig.mixed.samples.front(), 1.0F) - 1.0F) / Channels;
                    check(from > Place && IsSound(rig.mixed.samples, 0, from, After), "what plays goes on, sample by sample" + name);
                    check(rig.system.IsPlaying(voice) && rig.system.VoiceReadiness(voice) == Readiness::Ready, "under its id" + name);
                    rig.system.ReleaseSound(rig.sound);
                    check(!rig.RanOut(), "and runs out of nothing" + name);
                }
                {
                    Rig rig(check, OutputKind::Offline, Frames);
                    rig.decoder->stalled = true;
                    const VoiceId voice = rig.system.Play(rig.sound, VoiceStart{.volume = 1.0F, .startFrame = Place}).id;
                    check(rig.system.VoiceReadiness(voice) == Readiness::Waiting, "a start waits");
                    check(IsRefused(rig, voice, refusal, restart), "another is refused meanwhile" + name);
                    check(rig.system.VoiceReadiness(voice) == Readiness::Waiting, "the first one still waits" + name);
                    rig.decoder->stalled = false;
                    check(rig.WaitFor(voice), "and its place comes" + name);
                    rig.mixed.samples.clear();
                    while (rig.mixed.samples.size() < After * Channels)
                        rig.system.Update();
                    const auto from = static_cast<std::uint64_t>(std::max(rig.mixed.samples.front(), 1.0F) - 1.0F) / Channels;
                    check(from >= Place && from <= Place + Block * 2 && IsSound(rig.mixed.samples, 0, from, After),
                          "it starts from its own place" + name);
                }
            }
        }

        Limits one;
        one.voices = 1;
        Rig rig(check, OutputKind::Offline, Frames, one);
        const VoiceId voice = rig.system.Play(rig.sound, VoiceStart{}).id;
        check(rig.WaitFor(voice), "the only voice there is plays");
        check(rig.system.Play(rig.sound, VoiceStart{}).failure != nullptr, "a play without a free voice is refused");
        for (int block = 0; block < 8; ++block)
            rig.system.Update();
        check(rig.system.IsPlaying(voice), "and leaves the one that plays");
    }

    void Releases(Checks& check)
    {
        bool once = true;
        bool here = true;
        bool quiet = true;
        for (int round = 0; round < 200; ++round)
        {
            Rig rig(check, OutputKind::Offline, Rate * std::uint64_t{600});
            VoiceId voice;
            if (round % 4 != 0)
                voice = rig.system.Play(rig.sound, VoiceStart{.startFrame = round % 4 == 1 ? Rate * std::uint64_t{400} : 0}).id;
            if (round % 4 == 3)
                static_cast<void>(rig.WaitFor(voice));
            if (round % 2 == 0)
                rig.system.ReleaseSound(rig.sound);
            else
                rig.system.Shutdown();
            once = once && rig.decoder->releases == 1;
            here = here && rig.decoder->releasedOn == std::this_thread::get_id();
            for (int block = 0; block < 4; ++block)
                rig.system.Update();
            quiet = quiet && !rig.decoder->calledAfterRelease && !rig.system.IsPlaying(voice);
        }
        check(once, "a stream is released once, before ReleaseSound or Shutdown returns");
        check(here, "it is released on the thread that calls the System");
        check(quiet, "nothing is asked of a released stream, and its sound is over");
    }

    void KeepsUpInRealTime(Checks& check)
    {
        constexpr std::uint64_t Frames = Rate * std::uint64_t{600};
        Rig rig(check, OutputKind::NoSound, Frames);
        std::mt19937_64 random(9);
        VoiceId voice = rig.system.Play(rig.sound, VoiceStart{}).id;
        const auto play = [&](const double milliseconds) {
            const Clock::time_point begin = Clock::now();
            while (MillisecondsSince(begin) < milliseconds)
            {
                rig.system.Update();
                std::this_thread::sleep_for(std::chrono::milliseconds{2});
            }
        };
        for (int round = 0; round < 10; ++round)
        {
            const VoiceStart start{.pitch = round % 3 == 2 ? 2.0F : 1.0F, .startFrame = random() % (Frames - Rate * std::uint64_t{10})};
            voice = rig.system.Restart(voice, start).id;
            check(rig.WaitFor(voice), "a place is ready in real time");
            play(400.0);
        }
        // The decoder stands still for less than the library keeps, then for longer.
        rig.decoder->stalled = true;
        play(500.0);
        rig.decoder->stalled = false;
        play(300.0);
        check(rig.system.VoiceReadiness(voice) == Readiness::Ready, "the stream plays on");
        rig.system.ReleaseSound(rig.sound);
        check(!rig.RanOut(), "half a second without the decoder is not heard");

        const Made<SoundId> again = rig.system.CreateStream(rig.decoder->Stream());
        rig.decoder->releases = 0;
        voice = rig.system.Play(again.id, VoiceStart{}).id;
        check(rig.WaitFor(voice), "the program can give the stream again");
        rig.decoder->stalled = true;
        play(3000.0);
        rig.system.ReleaseSound(again.id);
        check(rig.RanOut(), "running out is told when the sound is released");
    }
}

int TestStreams()
{
    Checks check;
    PlaysWhole(check, 1.0F);
    PlaysWhole(check, 2.0F);
    StartsAnywhere(check);
    WaitsAndGivesWay(check);
    Fails(check);
    FailsWhileItWaits(check);
    ARefusalChangesNothing(check);
    Releases(check);
    KeepsUpInRealTime(check);
    return check.Failures();
}
