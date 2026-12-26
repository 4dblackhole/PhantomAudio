#include "SystemDeviceTests.h"

#include "System/MemorySource.h"
#include "System/SystemCore.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace PhantomAudio;

namespace
{
    constexpr int Rate = 48000;
    constexpr std::uint32_t Block = 256;
    // How far the moment a frame is heard may move across changes of the stream: a millisecond. The steered
    // devices tell their latency exactly, so what is left is rounding and the half millisecond a settled stream is
    // left off the line (AudioStreamHandover::SettleToleranceDivisor).
    constexpr std::int64_t HeardTolerance = Rate / 1000;
    // What a device may be off while it only guesses its latency: 2.5 ms, as measured on WASAPI's first blocks.
    constexpr std::int32_t GuessError = 120;
    // A steered device tells its latency by a guess for this part of a second: a tenth, as a stream is checked by
    // what its blocks say from an eighth of a second on.
    constexpr std::uint64_t GuessDivisor = 10;
    // A stream that told its latency wrongly is set right after this part of a second.
    constexpr std::uint64_t CheckDivisor = 4;
    // What every steered device takes beyond its buffer: 10 ms, so a latency can be told too short from the first
    // block on (the pacing output's buffer starts empty).
    constexpr std::uint32_t DeviceFrames = Rate / 100;

    // A sound whose samples say where it is: frame f is (f % 16384) + 1 on the left and (f / 16384) + 1 on the right,
    // in 16-bit steps, so silence and a sample in a ramp are told apart from a place.
    constexpr std::uint32_t CounterWrap = 16384;
    constexpr float SixteenBitSteps = 32768.0F;

    void Require(const bool condition, const std::string& message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    void Expect(const std::optional<std::string>& failed, const char* const what)
    {
        if (failed)
            throw std::runtime_error(std::string(what) + ": " + *failed);
    }

    [[nodiscard]] std::vector<float> Counter(const std::uint32_t frames)
    {
        std::vector<float> samples(static_cast<std::size_t>(frames) * 2);
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            samples[static_cast<std::size_t>(frame) * 2] = static_cast<float>(frame % CounterWrap + 1) / SixteenBitSteps;
            samples[static_cast<std::size_t>(frame) * 2 + 1] = static_cast<float>(frame / CounterWrap + 1) / SixteenBitSteps;
        }
        return samples;
    }

    // Plays `samples` (stereo, at Rate), which outlive the core.
    [[nodiscard]] VoiceId PlayOn(SystemCore& core, const std::vector<float>& samples)
    {
        const PcmMemory pcm{.samples = samples.data(), .frames = samples.size() / 2, .channels = 2, .sampleRate = Rate};
        const std::variant<SoundId, std::string> made = core.CreateSound(std::make_shared<MemorySource>(pcm));
        Require(std::holds_alternative<SoundId>(made), "The sound must be made.");
        const std::variant<VoiceId, std::string> played = core.Play(std::get<SoundId>(made), MixerVoiceStart{});
        Require(std::holds_alternative<VoiceId>(played), "The sound must play.");
        return std::get<VoiceId>(played);
    }

    [[nodiscard]] std::optional<std::int64_t> PlaceOf(const float left, const float right) noexcept
    {
        const float low = left * SixteenBitSteps;
        const float high = right * SixteenBitSteps;
        const bool whole = std::abs(low - std::round(low)) < 0.001F && std::abs(high - std::round(high)) < 0.001F;
        if (!whole || low < 0.5F || high < 0.5F)
            return std::nullopt;
        return (std::llround(high) - 1) * CounterWrap + (std::llround(low) - 1);
    }

    [[nodiscard]] std::int64_t TicksPerSecond()
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart;
    }

    // System time in frames.
    [[nodiscard]] std::int64_t FramesAt(const std::int64_t ticks, const std::int64_t ticksPerSecond)
    {
        return ticks / ticksPerSecond * Rate + ticks % ticksPerSecond * Rate / ticksPerSecond;
    }

    // The devices of a PC as the test arranges them, and what the outputs did with them. The program's thread only.
    struct DeviceWorld
    {
        // The system's default device first.
        std::vector<AudioDeviceInfo> devices;
        // Told by the next Update of an output, once.
        bool changed{};
        std::optional<std::string> lost;
        // The next opens fail, whatever the device.
        int opensToFail{};
        // A device of this name never opens.
        std::string broken;
        // A device of this name plays this many frames later than the others (a slow one, as over Bluetooth).
        std::string slow;
        std::uint32_t slowFrames{};
        // Every stream tells its latency this much too short (too long when negative) for its first tenth of a
        // second. Read by the output's thread.
        std::atomic<std::int32_t> guessError{};
        // Every device takes this many frames longer from now on, and says so: the audio engine behind it changed its
        // period while the stream plays. Read by the output's thread.
        std::atomic<std::int32_t> shiftFrames{};
        // Where the counter sound's frame 0 is heard, in frames of system time, block by block: written by the
        // output's thread, read once it stopped or by count.
        std::vector<std::int64_t> heard = std::vector<std::int64_t>(400000);
        std::atomic<std::size_t> heardCount{};
        std::int64_t ticksPerSecond = TicksPerSecond();
        // How often the output's thread woke, counted before the wake is mixed, and how many frames the stream that
        // plays was given before the block being mixed. Written by the output's thread.
        std::atomic<std::uint64_t> wakes{};
        std::atomic<std::uint64_t> streamed{};
        // As with WASAPI exclusive: a device that is open cannot be opened a second time.
        bool heldAlone{};
        std::vector<std::string> held;

        // Every open that was asked for, and the ones that opened.
        std::vector<AudioOutputRequest> requests;
        std::vector<std::string> opened;
        int closes{};

        void Set(std::vector<std::string> names, const int sampleRate = Rate)
        {
            devices.clear();
            for (std::string& name : names)
                devices.push_back(AudioDeviceInfo{.backend = OutputKind::Wasapi,
                                                  .driverIndex = static_cast<int>(devices.size()),
                                                  .name = std::move(name),
                                                  .sampleRate = sampleRate,
                                                  .speakerChannels = 2});
            changed = true;
        }
    };

    // An output with devices that plays to nothing: a NoSound output paces it. It stands for WASAPI.
    class SteeredOutput final : public IAudioOutput, private IAudioOutputSource
    {
    public:
        explicit SteeredOutput(DeviceWorld& world) : world_(world) {}
        ~SteeredOutput() override { Close(); }

        [[nodiscard]] OutputKind Kind() const noexcept override { return OutputKind::Wasapi; }
        [[nodiscard]] std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() override { return world_.devices; }

        [[nodiscard]] std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest& request) override
        {
            Close();
            world_.requests.push_back(request);
            const int index = request.deviceIndex.value_or(0);
            if (index < 0 || static_cast<std::size_t>(index) >= world_.devices.size())
                return std::string("There is no device to open.");
            const AudioDeviceInfo& device = world_.devices[static_cast<std::size_t>(index)];
            if (world_.opensToFail > 0)
            {
                --world_.opensToFail;
                return std::string("The device is not ready.");
            }
            if (device.name == world_.broken)
                return std::string("The device is broken.");
            if (world_.heldAlone && std::ranges::find(world_.held, device.name) != world_.held.end())
                return std::string("The device is in use.");

            auto paced = pace_->Open(AudioOutputRequest{.deviceIndex = std::nullopt,
                                                        .sampleRate = request.sampleRate.value_or(device.sampleRate),
                                                        .blockFrames = request.blockFrames});
            if (std::string* const reason = std::get_if<std::string>(&paced))
                return std::move(*reason);
            AudioOutputStream stream = std::get<AudioOutputStream>(paced);
            stream.deviceIndex = index;
            name_ = device.name;
            delayFrames_ = DeviceFrames + (name_ == world_.slow ? world_.slowFrames : 0);
            guessFrames_ = static_cast<std::uint64_t>(stream.sampleRate) / GuessDivisor;
            world_.held.push_back(name_);
            world_.opened.push_back(name_);
            return stream;
        }

        [[nodiscard]] std::optional<std::string> Start(IAudioOutputSource& source) override
        {
            source_ = &source;
            streamFrames_ = 0;
            world_.streamed.store(0, std::memory_order_release);
            return pace_->Start(*this);
        }

        [[nodiscard]] AudioOutputChanges Update() override
        {
            static_cast<void>(pace_->Update());
            AudioOutputChanges changes{.devicesChanged = std::exchange(world_.changed, false)};
            if (!name_.empty())
                changes.lost = std::exchange(world_.lost, std::nullopt);
            return changes;
        }

        void Stop() noexcept override { pace_->Stop(); }

        void Close() noexcept override
        {
            pace_->Close();
            if (name_.empty())
                return;
            std::erase(world_.held, name_);
            name_.clear();
            ++world_.closes;
        }

    private:
        // The pacing output's thread. The core is told the device's latency (a guess at first), and the block it
        // mixed says where the counter sound is heard by the latency the device really has.
        void Render(const AudioOutputBlock& block) noexcept override
        {
            const std::uint32_t latency = static_cast<std::uint32_t>(
                static_cast<std::int64_t>(block.latencyFrames) + delayFrames_ + world_.shiftFrames.load(std::memory_order_relaxed));
            AudioOutputBlock told = block;
            const std::int64_t guessed = static_cast<std::int64_t>(latency) - world_.guessError.load(std::memory_order_relaxed);
            told.latencyFrames = streamFrames_ < guessFrames_ ? static_cast<std::uint32_t>(std::max<std::int64_t>(guessed, 0)) : latency;
            if (block.performanceCounterTicks != wakeTicks_)
                world_.wakes.fetch_add(1, std::memory_order_release);
            wakeTicks_ = block.performanceCounterTicks;
            world_.streamed.store(streamFrames_, std::memory_order_release);
            streamFrames_ += block.frames;
            source_->Render(told);
            const std::size_t count = world_.heardCount.load(std::memory_order_relaxed);
            for (std::uint32_t frame = 0; frame < block.frames && count < world_.heard.size(); ++frame)
            {
                const std::optional<std::int64_t> place = PlaceOf(block.samples[frame * 2], block.samples[frame * 2 + 1]);
                if (!place)
                    continue;
                world_.heard[count] = FramesAt(block.performanceCounterTicks, world_.ticksPerSecond) + latency + frame - *place;
                world_.heardCount.store(count + 1, std::memory_order_release);
                break;
            }
        }

        // The test's; it outlives the core and its outputs.
        DeviceWorld& world_;
        std::unique_ptr<IAudioOutput> pace_ = CreateNoSoundAudioOutput();
        IAudioOutputSource* source_{}; // style-allow(raw-pointer-member): borrowed from Start until the pacing output stops
        // The device that is open; empty while closed.
        std::string name_;
        std::uint32_t delayFrames_{};
        // Frames of the stream for which the latency is a guess, and frames it was asked for so far.
        std::uint64_t guessFrames_{};
        // The time of the block before: blocks of one wake carry the same.
        std::int64_t wakeTicks_{};
        std::uint64_t streamFrames_{};
    };

    // A core on steered devices with one long sound playing, so there is a timeline to keep.
    struct Stage
    {
        explicit Stage(std::vector<std::string> names)
        {
            world.Set(std::move(names));
            world.changed = false;
            SystemSettings settings;
            settings.blockFrames = Block;
            settings.limits.voices = 8;
            Expect(core.Start(settings), "start");
            voice = PlayOn(core, counter);
            Run(200);
            heardAtFirst = Heard(0);
        }
        Stage(const Stage&) = delete;
        Stage& operator=(const Stage&) = delete;

        // Updates for a while, as a program's frames would.
        void Run(const int milliseconds)
        {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
            while (std::chrono::steady_clock::now() < until)
            {
                core.Update();
                for (std::string& line : core.TakeRecords())
                    records.push_back(std::move(line));
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }

        [[nodiscard]] std::string Playing() const
        {
            const std::optional<int> index = core.Stream().deviceIndex;
            const std::vector<AudioDeviceInfo>& devices = core.Devices();
            if (!index || static_cast<std::size_t>(*index) >= devices.size())
                return {};
            return devices[static_cast<std::size_t>(*index)].name;
        }

        [[nodiscard]] bool SoundLives() const { return core.Mixer()->IsVoiceLive(voice); }

        [[nodiscard]] bool Recorded(const std::string_view text) const
        {
            return std::ranges::any_of(records, [text](const std::string& line) { return line.find(text) != std::string::npos; });
        }

        // The sound goes on and the clock moved on from `before`.
        void RequireTimeline(const std::uint64_t before, const char* const when) const
        {
            Require(SoundLives(), std::string("The sound must go on ") + when + ".");
            Require(core.Clock() > before, std::string("The clock must go on ") + when + ".");
        }

        // Where the sound's frame 0 is heard, as the blocks from `from` on say it: the middle one of them.
        [[nodiscard]] std::int64_t Heard(const std::size_t from) const
        {
            const std::size_t count = world.heardCount.load(std::memory_order_acquire);
            Require(count > from, "The sound must be heard.");
            std::vector<std::int64_t> values(world.heard.begin() + static_cast<std::ptrdiff_t>(from),
                                             world.heard.begin() + static_cast<std::ptrdiff_t>(count));
            std::ranges::nth_element(values, values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2));
            return values[values.size() / 2];
        }

        // Plays on for a while and requires that the sound is heard when it was at the start, however the stream
        // changed in between.
        void RequireHeardAsBefore(const char* const when, const std::int64_t tolerance = HeardTolerance)
        {
            // Past the wait of a stream that was early and the quarter of a second after which a stream is checked.
            Run(550);
            const std::size_t from = world.heardCount.load(std::memory_order_acquire);
            Run(150);
            const std::int64_t moved = Heard(from) - heardAtFirst;
            Require(std::abs(moved) <= tolerance, std::string("The sound must be heard when it was before ") + when + ": it moved by " +
                                                      std::to_string(moved) + " frames.");
        }

        // After a change of device, with streams that tell their latency too long at first: runs to the wait in the
        // middle of the new stream. Says whether the clock's epoch moved with it. Empty when this thread was held for
        // so long that the wait's record cannot be told from the one of the stream's start.
        [[nodiscard]] std::optional<bool> TheEpochMovedWithTheWait()
        {
            // A wait at the stream's start is over, and recorded here, well before the stream is set right.
            const std::uint64_t checked = static_cast<std::uint64_t>(Rate) / CheckDivisor;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (world.streamed.load(std::memory_order_acquire) + checked / 4 < checked)
            {
                Require(std::chrono::steady_clock::now() < deadline, "The new stream must play.");
                Run(1);
            }
            Run(1);
            if (world.streamed.load(std::memory_order_acquire) >= checked)
                return std::nullopt;
            return TheEpochMovedWith("frames early");
        }

        // Runs until the core records `text` anew, a wait of the clock. Says whether the clock's epoch moved in the
        // frame that recorded it: whoever estimates the clock from a history of blocks must forget the history then.
        [[nodiscard]] bool TheEpochMovedWith(const std::string_view text)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (true)
            {
                Require(std::chrono::steady_clock::now() < deadline, "The core must record a wait: " + std::string(text));
                const std::uint64_t epoch = core.ClockEpoch();
                const std::size_t known = records.size();
                Run(1);
                const bool waited = std::ranges::any_of(records.begin() + static_cast<std::ptrdiff_t>(known), records.end(),
                                                        [text](const std::string& line) { return line.find(text) != std::string::npos; });
                if (waited)
                    return core.ClockEpoch() != epoch;
            }
        }

        // 20 seconds of the counter sound.
        std::vector<float> counter = Counter(Rate * 20);
        std::int64_t heardAtFirst{};
        DeviceWorld world;
        SystemCore core{[this](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi)
                return std::make_unique<SteeredOutput>(world);
            return CreateAudioOutput(kind);
        }};
        VoiceId voice;
        std::vector<std::string> records;
    };

    void AutomaticPlaysOnTheDefaultDevice()
    {
        Stage stage({"Speakers", "Headphones"});
        Require(stage.core.ActiveOutput() == OutputKind::Wasapi, "Automatic must open the device output.");
        Require(stage.core.RequestedOutput() == OutputKind::Automatic, "The request stays Automatic.");
        Require(stage.core.Devices().size() == 2 && stage.Playing() == "Speakers", "The default device must play, not " + stage.Playing() + ".");
        Require(stage.Recorded("playing on Speakers at 48000 Hz"), "The records must say what plays.");
        Require(!stage.world.requests.front().deviceIndex.has_value(), "The default device is asked for without an index.");
        // Asking for the output that Automatic stands for opens nothing.
        Expect(stage.core.SetOutput(OutputKind::Wasapi), "ask for WASAPI by name");
        Require(stage.world.requests.size() == 1 && stage.core.RequestedOutput() == OutputKind::Wasapi,
                "The output that plays must only be noted as the request.");
    }

    void TheDefaultDeviceIsFollowed()
    {
        Stage stage({"Speakers", "Headphones"});
        const std::uint64_t before = stage.core.Clock();
        stage.world.Set({"Headphones", "Speakers"});
        stage.Run(50);
        Require(stage.Playing() == "Headphones", "The new default device must play, not " + stage.Playing() + ".");
        Require(stage.world.closes == 1, "The old device must be closed once.");
        stage.RequireTimeline(before, "when the default device changes");
        stage.RequireHeardAsBefore("the default device changed");

        // A device that only joins the list changes nothing.
        const std::size_t opens = stage.world.opened.size();
        stage.world.Set({"Headphones", "Speakers", "Monitor"});
        stage.Run(50);
        Require(stage.world.opened.size() == opens && stage.core.Devices().size() == 3, "A new device must only join the list.");
        Require(stage.Recorded("still playing on Headphones"), "The records must say that the device plays on.");
    }

    void AChosenDeviceStays()
    {
        Stage stage({"Speakers", "Headphones", "Monitor"});
        Expect(stage.core.SetDevice(1), "choose Headphones");
        Require(stage.Playing() == "Headphones", "The chosen device must play.");
        const std::uint64_t before = stage.core.Clock();

        // Another default and another order: the chosen device plays on, at its new place in the list.
        const std::size_t opens = stage.world.opened.size();
        stage.world.Set({"Monitor", "Speakers", "Headphones"});
        stage.Run(50);
        Require(stage.world.opened.size() == opens, "A chosen device must not be opened again when the default changes.");
        Require(stage.core.Stream().deviceIndex == 2 && stage.Playing() == "Headphones", "The chosen device must be found at its new place.");

        // It is removed: the default takes over and the choice is forgotten, so the default is followed from here.
        stage.world.Set({"Monitor", "Speakers"});
        stage.world.lost = "The device was removed.";
        stage.Run(50);
        Require(stage.Playing() == "Monitor", "The default device must take over, not " + stage.Playing() + ".");
        Require(stage.Recorded("the chosen output device Headphones is gone"), "The records must say that the choice is gone.");
        stage.world.Set({"Speakers", "Monitor"});
        stage.Run(50);
        Require(stage.Playing() == "Speakers", "With the choice gone the default device must be followed.");
        stage.RequireTimeline(before, "through all of it");
        stage.RequireHeardAsBefore("the chosen device went and the default changed");

        // Choosing the device that plays opens nothing, and pins it.
        const std::size_t pinned = stage.world.opened.size();
        Expect(stage.core.SetDevice(0), "choose the device that plays");
        stage.world.Set({"Monitor", "Speakers"});
        stage.Run(50);
        Require(stage.world.opened.size() == pinned && stage.Playing() == "Speakers", "The device that plays must be pinned by choosing it.");
        Require(stage.core.SetDevice(5).has_value(), "An index outside the list must be refused.");
    }

    // The choice is let go: the default device plays and is followed again.
    void TheDefaultDeviceIsFollowedAgain()
    {
        Stage stage({"Speakers", "Headphones", "Monitor"});
        const std::size_t untouched = stage.world.opened.size();
        Expect(stage.core.FollowDefaultDevice(), "follow the default with nothing chosen");
        Require(stage.world.opened.size() == untouched && stage.Playing() == "Speakers", "With nothing chosen nothing must open again.");

        Expect(stage.core.SetDevice(1), "choose Headphones");
        Require(stage.Playing() == "Headphones", "The chosen device must play.");
        const std::uint64_t before = stage.core.Clock();
        Expect(stage.core.FollowDefaultDevice(), "let go of Headphones");
        Require(stage.Playing() == "Speakers", "The default device must play once the choice is let go, not " + stage.Playing() + ".");
        // The new stream has mixed nothing yet: the clock is looked at after it played for a moment.
        stage.Run(50);
        stage.RequireTimeline(before, "when the choice is let go");
        stage.RequireHeardAsBefore("the choice was let go");
        stage.world.Set({"Monitor", "Speakers", "Headphones"});
        stage.Run(50);
        Require(stage.Playing() == "Monitor", "The default device must be followed again.");

        // The chosen device is the default itself: letting go of it opens nothing.
        Expect(stage.core.SetDevice(0), "pin the default device");
        const std::size_t pinned = stage.world.opened.size();
        Expect(stage.core.FollowDefaultDevice(), "let go of the device that is the default");
        Require(stage.world.opened.size() == pinned && stage.Playing() == "Monitor", "Letting go of the default itself must open nothing.");
        stage.world.Set({"Speakers", "Monitor", "Headphones"});
        stage.Run(50);
        Require(stage.Playing() == "Speakers", "After that the default device must be followed.");

        // A default device that does not open: the reason is given and the chosen one stays chosen.
        Expect(stage.core.SetDevice(2), "choose Headphones again");
        stage.world.broken = "Speakers";
        Require(stage.core.FollowDefaultDevice().has_value(), "A default device that does not open must be told.");
        Require(stage.Playing() == "Headphones", "The chosen device must play on when the default does not open.");
        stage.world.broken.clear();
        stage.world.Set({"Monitor", "Speakers", "Headphones"});
        stage.Run(50);
        Require(stage.Playing() == "Headphones", "The choice must still hold after the refused change.");
        stage.RequireTimeline(before, "through all of it");
    }

    // No block asked for: the output opens its own, and tells which lengths it would take.
    void TheOutputsOwnBlockOpens()
    {
        Stage stage({"Speakers", "Headphones"});
        const std::uint64_t before = stage.core.Clock();
        Expect(stage.core.SetBlockFrames(0), "the output's own block");
        const AudioOutputStream own = stage.core.Stream();
        Require(own.ownBlockFrames > 0 && own.blockFrames == own.ownBlockFrames, "No block asked for must open the output's own.");
        Expect(stage.core.SetBlockFrames(Block), "a block of the test's length");
        Require(stage.core.Stream().blockFrames == Block && stage.core.Stream().ownBlockFrames == own.ownBlockFrames,
                "A length asked for must open, and the output's own block must stay what it is.");
        // It stays the request through another device.
        Expect(stage.core.SetBlockFrames(0), "the output's own block again");
        Expect(stage.core.SetDevice(1), "another device");
        Require(stage.core.Stream().blockFrames == own.ownBlockFrames, "The output's own block must be asked for on the next device too.");
        stage.Run(50);
        stage.RequireTimeline(before, "through the changes of the block");
        stage.RequireHeardAsBefore("the block changed to the output's own and back");
    }

    void NoSoundStandsInAndGivesWay()
    {
        Stage stage({"Speakers"});
        const std::uint64_t before = stage.core.Clock();
        stage.world.Set({});
        stage.world.lost = "The device was removed.";
        stage.Run(100);
        Require(stage.core.ActiveOutput() == OutputKind::NoSound, "NoSound must stand in when no device is left.");
        Require(stage.core.RequestedOutput() == OutputKind::Automatic, "The request stays as the program made it.");
        Require(stage.core.Devices().size() == 0 && !stage.core.Stream().deviceIndex.has_value(), "No device is listed or in use.");
        Require(stage.Recorded("was lost") && stage.Recorded("mixed unheard"), "The records must say what happened.");
        stage.RequireTimeline(before, "while NoSound stands in");
        const std::uint64_t unheard = stage.core.Clock();

        stage.world.Set({"Headphones"});
        stage.Run(100);
        Require(stage.core.ActiveOutput() == OutputKind::Wasapi && stage.Playing() == "Headphones",
                "The device output must play again when a device comes.");
        stage.RequireTimeline(unheard, "when the device output plays again");
        stage.RequireHeardAsBefore("NoSound stood in");
    }

    // A device that is there but not ready yet: no change of the list follows, so the tries shortly after find it.
    void AStandInIsTriedAgainShortlyAfter()
    {
        Stage stage({"Speakers"});
        const std::size_t asked = stage.world.requests.size();
        stage.world.opensToFail = 2;
        stage.world.lost = "The device stopped.";
        stage.Run(100);
        Require(stage.core.ActiveOutput() == OutputKind::NoSound, "NoSound must stand in while the device does not open.");
        Require(stage.core.Devices().size() == 1, "The device stays in the list while NoSound stands in.");
        stage.Run(1000);
        Require(stage.core.ActiveOutput() == OutputKind::NoSound, "The first try after 500 ms fails as arranged.");
        stage.Run(1200);
        Require(stage.core.ActiveOutput() == OutputKind::Wasapi, "The second try must bring the device back.");
        Require(stage.world.requests.size() == asked + 3, "Three opens: when it was lost and the two tries, not " +
                                                              std::to_string(stage.world.requests.size() - asked) + ".");
        Require(stage.SoundLives(), "The sound must go on.");
    }

    void AFailedChangeGoesBack()
    {
        Stage stage({"Speakers", "Broken", "Headphones"});
        stage.world.broken = "Broken";
        const std::uint64_t before = stage.core.Clock();
        Require(stage.core.SetDevice(1).has_value(), "A device that does not open must be refused.");
        Require(stage.core.ActiveOutput() == OutputKind::Wasapi && stage.Playing() == "Speakers", "The device that played must play on.");
        stage.Run(50);
        stage.RequireTimeline(before, "after a refused device");
        stage.RequireHeardAsBefore("a device was refused and the old one opened again");
        // The choice was not taken: the default is still followed.
        stage.world.Set({"Headphones", "Speakers", "Broken"});
        stage.Run(50);
        Require(stage.Playing() == "Headphones", "A refused choice must not pin anything.");

        // The setting that fails leaves the old one.
        stage.world.opensToFail = 1;
        Require(stage.core.SetBlockFrames(Block * 2).has_value(), "A buffer that does not open must be refused.");
        Require(stage.core.Stream().blockFrames == Block && stage.Playing() == "Headphones", "The buffer that played must play on.");
    }

    // An output that holds its device alone can only be opened again after it let go. Every change on the output
    // in use must work that way.
    void ADeviceHeldAloneCanBeOpenedAgain()
    {
        Stage stage({"Speakers", "Headphones"});
        stage.world.heldAlone = true;
        const std::uint64_t before = stage.core.Clock();
        Expect(stage.core.SetBlockFrames(Block * 2), "another block length on a device held alone");
        Require(stage.core.Stream().blockFrames == Block * 2, "The new block length must play.");
        Expect(stage.core.SetDevice(1), "another device");
        Expect(stage.core.SetDevice(0), "and back");
        stage.world.lost = "Another program took the device.";
        stage.Run(50);
        Require(stage.Playing() == "Speakers" && stage.world.held.size() == 1, "The lost device must be opened again, once.");
        Expect(stage.core.SetOutput(OutputKind::NoSound), "to NoSound");
        Require(stage.world.held.empty(), "NoSound must leave no device open.");
        Expect(stage.core.SetOutput(OutputKind::Wasapi), "back to the device");
        stage.RequireTimeline(before, "through every change");
        stage.RequireHeardAsBefore("the buffer, the device and the output changed");
    }

    void ThePlayingRateIsKept()
    {
        Stage stage({"Speakers"});
        const std::uint64_t before = stage.core.Clock();
        // The new default device runs at 44100 Hz. The voice lives, so the stream is asked for the mixer's rate.
        stage.world.Set({"Interface"}, 44100);
        stage.world.lost = "The device was removed.";
        stage.Run(50);
        Require(stage.world.requests.back().sampleRate == Rate, "A playing timeline must ask for its own rate.");
        Require(stage.core.Stream().sampleRate == Rate && stage.Playing() == "Interface", "The rate must stay.");
        Require(stage.Recorded("the device runs at 44100 Hz"), "The records must say that the output converts.");
        stage.RequireTimeline(before, "at another device's rate");
        stage.RequireHeardAsBefore("a device of another rate took over");

        // With no voice the device's own rate is taken.
        stage.core.Mixer()->StopVoice(stage.voice);
        stage.Run(50);
        Expect(stage.core.SetBlockFrames(Block * 2), "open again without a voice");
        Require(!stage.world.requests.back().sampleRate.has_value() && stage.core.Stream().sampleRate == 44100,
                "Without a voice the device's own rate must be taken.");
    }

    void AKindWithoutAnOutputIsRefused()
    {
        SystemCore core(&CreateAudioOutput);
        SystemSettings settings;
        settings.output = OutputKind::Asio;
        const std::optional<std::string> failed = core.Start(settings);
        Require(failed && failed->find("ASIO") != std::string::npos, "ASIO must be refused by name until there is such an output.");
        Require(!core.Running(), "A core that did not start is not running.");

        // The program goes on to another kind.
        settings.output = OutputKind::NoSound;
        Expect(core.Start(settings), "start on NoSound");
        Require(core.ActiveOutput() == OutputKind::NoSound, "NoSound must play.");
        Require(core.SetDevice(0).has_value(), "NoSound has no devices to choose from.");
    }

    // Devices that change with every frame, lost devices, chosen devices and buffers, all at once.
    void ChangesInQuickSuccession()
    {
        Stage stage({"Speakers", "Headphones", "Monitor"});
        const std::uint64_t clockBefore = stage.core.Clock();
        const auto timeBefore = std::chrono::steady_clock::now();
        constexpr int Rounds = 240;
        for (int round = 0; round < Rounds; ++round)
        {
            if (round % 3 == 0)
                stage.world.Set(round % 2 == 0 ? std::vector<std::string>{"Headphones", "Speakers", "Monitor"}
                                               : std::vector<std::string>{"Speakers", "Monitor"});
            if (round % 7 == 0)
                stage.world.lost = "The device was removed.";
            if (round % 11 == 0)
                static_cast<void>(stage.core.SetDevice(round % 3));
            if (round % 13 == 0)
                static_cast<void>(stage.core.SetBlockFrames(round % 2 == 0 ? Block : Block * 2));
            if (round % 40 == 39)
                stage.world.Set({});
            stage.core.Update();
            static_cast<void>(stage.core.TakeRecords());
        }
        stage.world.Set({"Speakers"});
        stage.Run(100);
        Require(stage.core.ActiveOutput() == OutputKind::Wasapi && stage.Playing() == "Speakers", "A device must play at the end.");
        Require(stage.world.held.size() == 1, "One device must be open at the end, not " + std::to_string(stage.world.held.size()) + ".");
        Require(stage.SoundLives(), "The sound must have lived through " + std::to_string(Rounds) + " rounds of changes.");
        // Most streams were closed before they played what they had mixed. The clock waited for each of them, so
        // the sound is where it was, not ahead by a buffer for every change.
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - timeBefore).count();
        const double moved = static_cast<double>(stage.core.Clock() - clockBefore) / Rate;
        std::cout << "Device changes: " << stage.world.requests.size() << " opens in " << Rounds << " rounds, " << seconds
                  << " s, the clock moved " << moved << " s.\n";
        stage.RequireHeardAsBefore(("the device changed " + std::to_string(stage.world.requests.size()) + " times").c_str());
    }

    // A device that takes 200 ms longer, as over Bluetooth. Going there the timeline skips what the device adds;
    // coming back the fast device would play what the slow one had not reached yet, so it waits in silence.
    void ASlowerDeviceIsHeardAtTheSameTime()
    {
        Stage stage({"Speakers", "Bluetooth"});
        constexpr std::uint32_t Slower = Rate / 5;
        stage.world.slow = "Bluetooth";
        stage.world.slowFrames = Slower;
        Expect(stage.core.SetDevice(1), "to the slow device");
        stage.RequireHeardAsBefore("the slow device took over");
        Require(stage.Recorded("frames passed while the output changed"), "The records must say that the timeline skipped.");
        Require(!stage.Recorded("frames early"), "A slower device has nothing to wait for.");

        Expect(stage.core.SetDevice(0), "back to the fast device");
        // The opening takes no time here, so the 200 ms and the slow device's buffer are waited: the clock stands
        // still meanwhile. It is read once the slow device's stream has stopped.
        const std::uint64_t clockBefore = stage.core.Clock();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const std::uint64_t moved = stage.core.Clock() - clockBefore;
        Require(moved == 0, "The clock must stand still while the fast device waits, not move by " + std::to_string(moved) + " frames.");
        stage.RequireHeardAsBefore("the fast device took over again");
        Require(stage.Recorded("frames early; it played silence while the timeline waited"), "The records must say that the output waited.");

        // Back and forth without a pause in between.
        for (int change = 0; change < 20; ++change)
            Expect(stage.core.SetDevice(change % 2 == 0 ? 1 : 0), "between the slow and the fast device");
        stage.RequireHeardAsBefore("20 changes between a slow and a fast device");
    }

    // Devices that tell their latency 2.5 ms too short at first, as WASAPI may. A stream is set on the line once more
    // when it has played for a quarter of a second, so neither slow changes (each stream settled) nor quick ones
    // (none settled) move the sound, however many there are.
    void GuessedLatenciesDoNotAddUp()
    {
        Stage stage({"Speakers", "Headphones"});
        stage.Run(300);
        stage.world.guessError.store(GuessError, std::memory_order_relaxed);
        constexpr int SlowChanges = 12;
        for (int change = 0; change < SlowChanges; ++change)
        {
            Expect(stage.core.SetDevice(change % 2 == 0 ? 1 : 0), "another device");
            stage.Run(500);
            if (change % 4 == 3)
                stage.RequireHeardAsBefore((std::to_string(change + 1) + " devices that guessed their latency").c_str());
        }
        Require(stage.Recorded("frames passed while the output changed"), "The guess must be made up for once the stream tells its latency.");

        constexpr int QuickChanges = 30;
        for (int change = 0; change < QuickChanges; ++change)
        {
            Expect(stage.core.SetBlockFrames(change % 2 == 0 ? Block * 2 : Block), "another block length");
            stage.Run(change % 3 * 20);
        }
        stage.RequireHeardAsBefore("30 quick changes of the buffer");
        const std::int64_t moved = stage.Heard(stage.world.heardCount.load(std::memory_order_acquire) - 10) - stage.heardAtFirst;
        std::cout << "Guessed latencies: after " << SlowChanges << " slow and " << QuickChanges << " quick changes the sound is heard "
                  << moved << " frames from where it was.\n";
    }

    // A stream that turns out to be early once it tells its latency waits in the middle of playing. The clock's epoch
    // must move then: what an estimate remembers of the blocks before the wait would keep it ahead by the wait.
    void AWaitInAStreamBeginsANewEpoch()
    {
        Stage stage({"Speakers", "Headphones"});
        stage.Run(400);
        // 10 ms too long.
        stage.world.guessError.store(-Rate / 100, std::memory_order_relaxed);
        constexpr int Attempts = 8;
        std::optional<bool> moved;
        for (int attempt = 0; attempt < Attempts && !moved; ++attempt)
        {
            Expect(stage.core.SetDevice(attempt % 2 == 0 ? 1 : 0), "another device");
            moved = stage.TheEpochMovedWithTheWait();
        }
        Require(moved.has_value(), "The PC was too busy to tell the wait in the middle of a stream from the one at its start, " +
                                       std::to_string(Attempts) + " times.");
        Require(*moved, "The clock's epoch must move when the clock waited in the middle of a stream.");
        stage.RequireHeardAsBefore("a stream waited in the middle of playing");
    }

    // The device begins to take longer, then shorter, while its stream plays. A quarter of a second later the
    // timeline has skipped or waited, and the sound is heard when it was.
    void AShiftWhilePlayingIsMadeUpFor()
    {
        Stage stage({"Speakers"});
        stage.Run(400);
        const std::size_t opens = stage.world.opened.size();
        constexpr std::int32_t Later = Rate / 80;
        stage.world.shiftFrames.store(Later, std::memory_order_relaxed);
        stage.Run(100);
        const std::int64_t unanswered = stage.Heard(stage.world.heardCount.load(std::memory_order_acquire) - 3) - stage.heardAtFirst;
        Require(std::abs(unanswered - Later) <= HeardTolerance, "Until the check the sound is heard as late as the device made it, not " +
                                                                    std::to_string(unanswered) + " frames.");
        stage.RequireHeardAsBefore("the device began to play later");
        Require(stage.Recorded("frames later; the timeline skipped them (1 shifts on this stream)"),
                "The records must say what was skipped and how often.");

        // The clock waits for the 480 frames the device plays earlier, and its epoch moves.
        stage.Run(400);
        stage.world.shiftFrames.store(Later - Rate / 100, std::memory_order_relaxed);
        Require(stage.TheEpochMovedWith("frames earlier; it played silence while the timeline waited (2 shifts on this stream)"),
                "The clock's epoch must move when the clock waited for a shift.");
        stage.RequireHeardAsBefore("the device began to play earlier");
        Require(stage.world.opened.size() == opens && stage.SoundLives(), "A shift opens nothing and the sound goes on.");
    }

    // What another program's stream asks of its source: silence.
    class SilentSource final : public IAudioOutputSource
    {
    public:
        void Render(const AudioOutputBlock& block) noexcept override { std::ranges::fill(block.samples, 0.0F); }
    };

    // The real WASAPI output, with every block noted: where the block says the timeline is heard, in frames of system
    // time less the clock. Taken at the block's end, where the clock was read, with the latency the core tells (the
    // device's and what a stream that is read at a pace is read ahead).
    struct Listened
    {
        SystemCore* core{}; // style-allow(raw-pointer-member): the test's, set before the output starts
        std::vector<std::int64_t> lines = std::vector<std::int64_t>(100000);
        std::atomic<std::size_t> count{};
        std::int64_t ticksPerSecond = TicksPerSecond();

        // The middle one of what the blocks from `from` on said, in frames of system time at `rate`.
        [[nodiscard]] std::int64_t Line(const std::size_t from) const
        {
            const std::size_t noted = count.load(std::memory_order_acquire);
            Require(noted > from, "The device must have asked for blocks.");
            std::vector<std::int64_t> values(lines.begin() + static_cast<std::ptrdiff_t>(from), lines.begin() + static_cast<std::ptrdiff_t>(noted));
            std::ranges::nth_element(values, values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2));
            return values[values.size() / 2];
        }
    };

    class ListeningOutput final : public IAudioOutput, private IAudioOutputSource
    {
    public:
        explicit ListeningOutput(Listened& listened) : listened_(listened) {}

        [[nodiscard]] OutputKind Kind() const noexcept override { return device_->Kind(); }
        [[nodiscard]] std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() override { return device_->Devices(); }
        [[nodiscard]] std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest& request) override
        {
            auto opened = device_->Open(request);
            if (const AudioOutputStream* const stream = std::get_if<AudioOutputStream>(&opened))
                rate_ = stream->sampleRate;
            return opened;
        }
        [[nodiscard]] std::optional<std::string> Start(IAudioOutputSource& source) override
        {
            source_ = &source;
            return device_->Start(*this);
        }
        void Stop() noexcept override { device_->Stop(); }
        void Close() noexcept override { device_->Close(); }
        [[nodiscard]] AudioOutputChanges Update() override { return device_->Update(); }

    private:
        void Render(const AudioOutputBlock& block) noexcept override
        {
            source_->Render(block);
            const std::size_t count = listened_.count.load(std::memory_order_relaxed);
            if (count >= listened_.lines.size())
                return;
            const std::int64_t ticks = block.performanceCounterTicks;
            const std::int64_t heard = ticks / listened_.ticksPerSecond * rate_ + ticks % listened_.ticksPerSecond * rate_ / listened_.ticksPerSecond +
                                       listened_.core->OutputLatencyFrames() + block.frames;
            listened_.lines[count] = heard - static_cast<std::int64_t>(listened_.core->Clock());
            listened_.count.store(count + 1, std::memory_order_release);
        }

        // The test's; it outlives the core and its outputs.
        Listened& listened_;
        std::unique_ptr<IAudioOutput> device_ = CreateAudioOutput(OutputKind::Wasapi);
        IAudioOutputSource* source_{}; // style-allow(raw-pointer-member): borrowed from Start until the device stops
        std::int64_t rate_{};
    };

    // Through WASAPI on this PC's devices, with a quiet tone.
    void ThisComputersDevices()
    {
        {
            SystemCore core(&CreateAudioOutput);
            SystemSettings settings;
            settings.blockFrames = 480;
            if (const std::optional<std::string> failed = core.Start(settings))
            {
                std::cout << "This PC has no playback device that opens (" << *failed << "); the device part was skipped.\n";
                return;
            }
            Require(!core.Devices().empty() && core.Stream().deviceIndex == 0, "The default device must be in use and first in the list.");
            for (int update = 0; update < 100; ++update)
            {
                core.Update();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            Require(core.OutputLatencyFrames() > 0, "A device has a latency, and the core must tell it.");
            std::cout << "  latency: " << core.OutputLatencyFrames() << " frames at " << core.Stream().sampleRate << " Hz\n";
        }

        constexpr double Loudness = 0.05;
        // A minute: the part with another program's stream waits for the audio engine twice.
        std::vector<float> tone(static_cast<std::size_t>(Rate) * 2 * 60);
        for (std::size_t frame = 0; frame < tone.size() / 2; ++frame)
        {
            const double sample = Loudness * std::sin(2.0 * std::numbers::pi * 440.0 * static_cast<double>(frame) / Rate);
            tone[frame * 2] = tone[frame * 2 + 1] = static_cast<float>(sample);
        }

        Listened listened;
        SystemCore core([&listened](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi)
                return std::make_unique<ListeningOutput>(listened);
            return CreateAudioOutput(kind);
        });
        listened.core = &core;
        SystemSettings settings;
        settings.blockFrames = 480;
        Expect(core.Start(settings), "start the core");
        const auto report = [&core] {
            for (const std::string& line : core.TakeRecords())
                std::cout << "  " << line << '\n';
        };
        const VoiceId voice = PlayOn(core, tone);

        // How far the clock moves in a wait, as a part of the system clock's time.
        const auto pace = [&core](const int milliseconds) {
            const std::uint64_t before = core.Clock();
            const auto since = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() < since + std::chrono::milliseconds(milliseconds))
            {
                core.Update();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
            return static_cast<double>(core.Clock() - before) / (seconds * core.Stream().sampleRate);
        };
        const double first = pace(500);
        Require(first > 0.9 && first < 1.1, "The clock must run at the device's pace, not " + std::to_string(first) + " of it.");
        report();
        // Where the tone is heard before anything changes, by the blocks of the last 200 ms.
        const std::size_t settled = listened.count.load(std::memory_order_acquire);
        static_cast<void>(pace(200));
        const std::int64_t lineBefore = listened.Line(settled);
        // What the device may be off while it guesses its latency: 2.5 ms.
        const std::int64_t tolerance = core.Stream().sampleRate / 400;
        const auto requireHeardAsBefore = [&](const char* const when) {
            // Past the quarter of a second after which a stream is checked.
            static_cast<void>(pace(500));
            const std::size_t from = listened.count.load(std::memory_order_acquire);
            static_cast<void>(pace(200));
            const std::int64_t moved = listened.Line(from) - lineBefore;
            std::cout << "  " << when << ": the tone is heard " << moved << " frames from where it was\n";
            Require(std::abs(moved) <= tolerance, std::string("The tone must be heard when it was before, ") + when + ": it moved by " +
                                                      std::to_string(moved) + " frames.");
        };

        // The small buffer and back, another device and back, NoSound and back: the tone lives, the rate stays (the
        // voice is live) and the clock keeps its pace.
        const int rate = core.Stream().sampleRate;
        const std::uint64_t clockBefore = core.Clock();
        const auto timeBefore = std::chrono::steady_clock::now();
        for (const std::uint32_t block : {128U, 480U, 128U, 480U})
        {
            Expect(core.SetBlockFrames(block), "another block length");
            static_cast<void>(pace(60));
            std::cout << "  asked for blocks of " << block << ": blocks of " << core.Stream().blockFrames << ", latency "
                      << core.OutputLatencyFrames() << " frames\n";
        }
        requireHeardAsBefore("after four changes of the buffer");
        // The device's own block, and the lengths it says it takes: the shortest, the longest, one below and one above.
        Expect(core.SetBlockFrames(0U), "the device's own block");
        const AudioOutputStream own = core.Stream();
        std::cout << "  the device's own block is " << own.ownBlockFrames << " frames; it takes " << own.blockLengths.least << " to "
                  << own.blockLengths.most << " in steps of " << own.blockLengths.step << '\n';
        Require(own.blockFrames == own.ownBlockFrames, "No block asked for must open the device's own.");
        Require(own.blockLengths.least > 0 && own.blockLengths.least <= own.blockLengths.most && own.blockLengths.step > 0,
                "The device must tell the block lengths it takes.");
        Require(own.blockLengths.most == own.ownBlockFrames, "The longest length a shared device takes is its own block.");
        const auto opens = [&](const std::uint32_t asked, const std::uint32_t expected) {
            Expect(core.SetBlockFrames(asked), "a block length of the device's range");
            static_cast<void>(pace(60));
            Require(core.Stream().blockFrames == expected, "Asked for blocks of " + std::to_string(asked) + ", the device must open " +
                                                               std::to_string(expected) + ", not " +
                                                               std::to_string(core.Stream().blockFrames) + ".");
            Require(core.Stream().ownBlockFrames == own.ownBlockFrames && core.Stream().blockLengths.least == own.blockLengths.least,
                    "What the device takes must not depend on the block that plays.");
        };
        opens(own.blockLengths.least, own.blockLengths.least);
        opens(own.blockLengths.most, own.blockLengths.most);
        opens(1U, own.blockLengths.least);
        opens(own.blockLengths.most + 1, own.ownBlockFrames);
        if (own.blockLengths.least + own.blockLengths.step <= own.blockLengths.most)
            opens(own.blockLengths.least + 1, own.blockLengths.least + own.blockLengths.step);
        requireHeardAsBefore("after the device's own block and the ends of its range");
        Expect(core.SetBlockFrames(128U), "the small buffer");
        requireHeardAsBefore("on the small buffer");
        const int other = static_cast<int>(core.Devices().size()) - 1;
        if (other > 0)
        {
            const std::optional<std::string> failed = core.SetDevice(other);
            std::cout << "  device " << other << ": " << (failed ? *failed : std::string("opened")) << '\n';
            static_cast<void>(pace(120));
            Expect(core.SetDevice(0), "back to the default device");
            requireHeardAsBefore("after another device");
        }
        Expect(core.SetOutput(OutputKind::NoSound), "to NoSound");
        static_cast<void>(pace(100));
        Expect(core.SetOutput(OutputKind::Automatic), "back to the device");
        Require(core.ActiveOutput() == OutputKind::Wasapi, "Automatic must open the device again.");
        requireHeardAsBefore("after NoSound");
        // Buffers in quick succession, without a frame in between.
        for (int change = 0; change < 12; ++change)
            Expect(core.SetBlockFrames(change % 2 == 0 ? 128U : 480U), "buffers in quick succession");
        report();

        Require(core.Mixer()->IsVoiceLive(voice), "The tone must have lived through every change.");
        Require(core.Stream().sampleRate == rate, "The rate must stay while the tone plays.");
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - timeBefore).count();
        const double moved = static_cast<double>(core.Clock() - clockBefore) / rate;
        std::cout << "  through the changes the clock moved " << moved << " s in " << seconds << " s\n";
        requireHeardAsBefore("after 12 buffers in quick succession");

        // Another program's stream on the same device, with blocks of 128 frames: opening it makes the audio engine
        // run at a shorter period, and some ten seconds after it closed the engine goes back. Both move the sound
        // of the stream that plays; neither may stay.
        Expect(core.SetBlockFrames(480U), "the usual buffer");
        static_cast<void>(pace(600));
        report();
        for (int round = 0; round < 2; ++round)
        {
            SilentSource silence;
            const std::unique_ptr<IAudioOutput> another = CreateAudioOutput(OutputKind::Wasapi);
            const auto anotherOpened = another->Open(AudioOutputRequest{std::nullopt, std::nullopt, 128U});
            Require(std::holds_alternative<AudioOutputStream>(anotherOpened), "Another stream must open on the device.");
            Expect(another->Start(silence), "start the other stream");
            static_cast<void>(pace(1000));
            another->Stop();
            another->Close();
            requireHeardAsBefore("with another stream of 128-frame blocks opened and closed");
            static_cast<void>(pace(11000));
            requireHeardAsBefore("11 s after it closed");
            report();
        }
        Require(core.Mixer()->IsVoiceLive(voice), "The tone must have lived through the other stream.");
        const double last = pace(500);
        Require(last > 0.9 && last < 1.1, "The clock must keep its pace after the changes, not " + std::to_string(last) + " of it.");
    }
}

int TestSystemDevices()
{
    try
    {
        AutomaticPlaysOnTheDefaultDevice();
        TheDefaultDeviceIsFollowed();
        AChosenDeviceStays();
        TheDefaultDeviceIsFollowedAgain();
        TheOutputsOwnBlockOpens();
        NoSoundStandsInAndGivesWay();
        AStandInIsTriedAgainShortlyAfter();
        AFailedChangeGoesBack();
        ADeviceHeldAloneCanBeOpenedAgain();
        ThePlayingRateIsKept();
        AKindWithoutAnOutputIsRefused();
        ChangesInQuickSuccession();
        ASlowerDeviceIsHeardAtTheSameTime();
        GuessedLatenciesDoNotAddUp();
        AWaitInAStreamBeginsANewEpoch();
        AShiftWhilePlayingIsMadeUpFor();
        ThisComputersDevices();
        std::cout << "System devices passed.\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "System devices failed: " << error.what() << '\n';
        return 1;
    }
}
