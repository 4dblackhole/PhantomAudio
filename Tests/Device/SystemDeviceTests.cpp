#include "SystemDeviceTests.h"

#include "MixedBlocks.h"
#include "PeriodicOutput.h"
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
#include <span>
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
    // How far the moment a frame is mixed may move across changes of the stream: a millisecond. What is left is how
    // promptly the threads wake and the half millisecond a settled stream is left off the line
    // (AudioStreamHandover::ToleranceDivisor).
    constexpr std::int64_t MixedTolerance = Rate / 1000;
    // Blocks that tell when the sound is mixed right now: a twentieth of a second.
    constexpr std::size_t FewBlocks = 10;
    // What a device's first blocks may be off: 2.5 ms, as measured on WASAPI's.
    constexpr std::int32_t FirstError = 120;
    // A steered device's first blocks are those of this part of a second: a tenth, as a stream is checked by what its
    // blocks say from an eighth of a second on.
    constexpr std::uint64_t GuessDivisor = 10;
    // A stream that told its latency wrongly is set right after this part of a second.
    constexpr std::uint64_t CheckDivisor = 4;
    // What every steered device takes beyond its buffer: 10 ms, so a latency can be told too short from the first
    // block on (the periodic output's buffer starts empty).
    constexpr std::uint32_t DeviceFrames = Rate / 100;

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

    // A quiet hum (stereo, at Rate).
    [[nodiscard]] std::vector<float> Hum(const std::uint32_t frames)
    {
        constexpr double Loudness = 0.05;
        std::vector<float> samples(static_cast<std::size_t>(frames) * 2);
        for (std::size_t frame = 0; frame < frames; ++frame)
            samples[frame * 2] = samples[frame * 2 + 1] =
                static_cast<float>(Loudness * std::sin(2.0 * std::numbers::pi * 440.0 * static_cast<double>(frame) / Rate));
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
        // Every stream asks for its blocks this many frames later (earlier when negative) for its first tenth of a second
        // than after it. Read by the output's thread.
        std::atomic<std::int32_t> firstLate{};
        // Frames every device has not taken by now though their time passed (taken too much when negative): it asks for
        // its blocks that much later. Read by the output's thread.
        std::atomic<std::int32_t> notTaken{};
        // Every device takes this many frames longer from now on, and says so: the audio engine behind it changed its
        // period while the stream plays. Read by the output's thread.
        std::atomic<std::int32_t> shiftFrames{};
        // The core that plays on these devices, set before it starts.
        const SystemCore* core{}; // style-allow(raw-pointer-member): the stage's, which owns both
        // The blocks and the core's clock after each: written by the output's thread, read once it stopped or by count.
        std::vector<MixedBlock> mixed = std::vector<MixedBlock>(400000);
        std::atomic<std::size_t> mixedCount{};
        std::int64_t ticksPerSecond = TicksPerSecond();
        // How many frames the stream that plays was given before the block being mixed. Written by the output's thread.
        std::atomic<std::uint64_t> streamed{};
        // As with WASAPI exclusive: a device that is open cannot be opened a second time.
        bool heldAlone{};
        std::vector<std::string> held;
        // The output that stands for WASAPI exclusive. While a reason is set no device can be held alone, and a device
        // of the name never can (it takes no format that way).
        std::optional<std::string> aloneRefused;
        std::string notAlone;
        // The devices held alone now. Such a device opens for nobody else, and a device that plays for somebody cannot
        // be held alone: the core has to let go of the one before it opens the other.
        std::vector<std::string> alone;
        // The kind of every stream that opened, beside `opened`.
        std::vector<OutputKind> openedKinds;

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

    // An output with devices that plays to nothing, woken as by one (PeriodicOutput). It stands for WASAPI, shared or
    // exclusive.
    class SteeredOutput final : public IAudioOutput, private IAudioOutputSource
    {
    public:
        explicit SteeredOutput(DeviceWorld& world, const OutputKind kind = OutputKind::Wasapi) : world_(world), kind_(kind) {}
        ~SteeredOutput() override { Close(); }

        [[nodiscard]] OutputKind Kind() const noexcept override { return kind_; }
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
            if (std::optional<std::string> refused = Refusal(device.name))
                return std::move(*refused);

            auto paced = pace_.Open(AudioOutputRequest{.deviceIndex = std::nullopt,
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
            world_.openedKinds.push_back(kind_);
            if (kind_ == OutputKind::WasapiExclusive)
                world_.alone.push_back(name_);
            return stream;
        }

        [[nodiscard]] std::optional<std::string> Start(IAudioOutputSource& source) override
        {
            source_ = &source;
            streamFrames_ = 0;
            world_.streamed.store(0, std::memory_order_release);
            return pace_.Start(*this);
        }

        [[nodiscard]] AudioOutputChanges Update() override
        {
            static_cast<void>(pace_.Update());
            AudioOutputChanges changes{.devicesChanged = std::exchange(world_.changed, false)};
            if (!name_.empty())
                changes.lost = std::exchange(world_.lost, std::nullopt);
            return changes;
        }

        void Stop() noexcept override { pace_.Stop(); }

        void Close() noexcept override
        {
            pace_.Close();
            if (name_.empty())
                return;
            std::erase(world_.held, name_);
            std::erase(world_.alone, name_);
            name_.clear();
            ++world_.closes;
        }

    private:
        // Why the device does not open for this kind of output, as Windows would refuse it.
        [[nodiscard]] std::optional<std::string> Refusal(const std::string& device) const
        {
            if (std::ranges::find(world_.alone, device) != world_.alone.end())
                return "The device is held alone.";
            if (kind_ != OutputKind::WasapiExclusive)
                return std::nullopt;
            if (world_.aloneRefused)
                return world_.aloneRefused;
            if (device == world_.notAlone)
                return "The device takes no format alone.";
            if (std::ranges::find(world_.held, device) != world_.held.end())
                return "The device plays for somebody else.";
            return std::nullopt;
        }

        // The periodic output's thread. The core is told the device's latency (a guess at first).
        void Render(const AudioOutputBlock& block) noexcept override
        {
            const std::uint32_t latency = static_cast<std::uint32_t>(
                static_cast<std::int64_t>(block.latencyFrames) + delayFrames_ + world_.shiftFrames.load(std::memory_order_relaxed));
            AudioOutputBlock told = block;
            const std::int64_t guessed = static_cast<std::int64_t>(latency) - world_.guessError.load(std::memory_order_relaxed);
            const bool first = streamFrames_ < guessFrames_;
            const std::int64_t late = world_.notTaken.load(std::memory_order_relaxed) + (first ? world_.firstLate.load(std::memory_order_relaxed) : 0);
            told.performanceCounterTicks += late * world_.ticksPerSecond / Rate;
            told.latencyFrames = first ? static_cast<std::uint32_t>(std::max<std::int64_t>(guessed, 0)) : latency;
            world_.streamed.store(streamFrames_, std::memory_order_release);
            streamFrames_ += block.frames;
            source_->Render(told);
            const std::size_t count = world_.mixedCount.load(std::memory_order_relaxed);
            if (count >= world_.mixed.size())
                return;
            world_.mixed[count] = MixedBlock{.asked = FramesAt(told.performanceCounterTicks, world_.ticksPerSecond),
                                             .frames = block.frames,
                                             .clock = world_.core->Clock()};
            world_.mixedCount.store(count + 1, std::memory_order_release);
        }

        // The test's; it outlives the core and its outputs.
        DeviceWorld& world_;
        OutputKind kind_;
        PeriodicOutput pace_;
        IAudioOutputSource* source_{}; // style-allow(raw-pointer-member): borrowed from Start until the periodic output stops
        // The device that is open; empty while closed.
        std::string name_;
        std::uint32_t delayFrames_{};
        // Frames of the stream for which the latency is a guess, and frames it was asked for so far.
        std::uint64_t guessFrames_{};
        std::uint64_t streamFrames_{};
    };

    // What a core starts with, and the devices as they are at that time.
    struct Beginning
    {
        OutputKind output{OutputKind::Automatic};
        // Why no device can be held alone.
        std::optional<std::string> aloneRefused;
        // The place in the list of the device the program asks for.
        std::optional<int> device;
        // A device of this name cannot be held alone.
        std::string notAlone;
    };

    [[nodiscard]] SystemSettings SettingsOf(const Beginning& beginning)
    {
        SystemSettings settings;
        settings.output = beginning.output;
        settings.device = beginning.device;
        settings.blockFrames = Block;
        settings.limits.voices = 8;
        return settings;
    }

    // A core on steered devices with one long sound playing, so there is a timeline to keep.
    struct Stage
    {
        // `output` is what the core starts with; `aloneRefused` is why no device can be held alone at that time.
        explicit Stage(std::vector<std::string> names, const OutputKind output = OutputKind::Automatic,
                       std::optional<std::string> aloneRefused = std::nullopt)
            : Stage(std::move(names), Beginning{.output = output, .aloneRefused = std::move(aloneRefused)})
        {
        }

        Stage(std::vector<std::string> names, const Beginning& beginning)
        {
            world.Set(std::move(names));
            world.changed = false;
            world.core = &core;
            world.aloneRefused = beginning.aloneRefused;
            world.notAlone = beginning.notAlone;
            Expect(core.Start(SettingsOf(beginning)), "start");
            voice = PlayOn(core, hum);
            // The first wake fills the whole buffer, which is not how the others mix.
            Run(100);
            const std::size_t from = world.mixedCount.load(std::memory_order_acquire);
            Run(200);
            mixedAtFirst = Mixed(from);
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

        // When the sound's frame 0 is mixed, as the blocks from `from` on say it.
        [[nodiscard]] std::int64_t Mixed(const std::size_t from) const
        {
            const std::size_t count = world.mixedCount.load(std::memory_order_acquire);
            Require(count > from, "The sound must be mixed.");
            return std::llround(MixedLine(std::span<const MixedBlock>(world.mixed).subspan(from, count - from)));
        }

        // Plays on for a while and requires that the sound is mixed when it was at the start, however the stream
        // changed in between.
        void RequireMixedAsBefore(const char* const when, const std::int64_t tolerance = MixedTolerance)
        {
            // Past the wait of a stream that was early and the quarter of a second after which a stream is checked.
            Run(550);
            const std::size_t from = world.mixedCount.load(std::memory_order_acquire);
            Run(150);
            const std::int64_t moved = Mixed(from) - mixedAtFirst;
            Require(std::abs(moved) <= tolerance, std::string("The sound must be mixed when it was before ") + when + ": it moved by " +
                                                      std::to_string(moved) + " frames.");
        }

        // After a change of device, with streams whose first blocks come too late: runs to the wait in the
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

        // 20 seconds.
        std::vector<float> hum = Hum(Rate * 20);
        std::int64_t mixedAtFirst{};
        DeviceWorld world;
        SystemCore core{[this](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi || kind == OutputKind::WasapiExclusive)
                return std::make_unique<SteeredOutput>(world, kind);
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
        stage.RequireMixedAsBefore("the default device changed");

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
        stage.RequireMixedAsBefore("the chosen device went and the default changed");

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
        stage.RequireMixedAsBefore("the choice was let go");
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
        stage.RequireMixedAsBefore("the block changed to the output's own and back");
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
        stage.RequireMixedAsBefore("NoSound stood in");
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
        stage.RequireMixedAsBefore("a device was refused and the old one opened again");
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
        stage.RequireMixedAsBefore("the buffer, the device and the output changed");
    }

    // WASAPI exclusive. The request stays whatever plays; ActiveOutput tells what does.
    [[nodiscard]] bool HeldAlone(const Stage& stage, const std::string_view device)
    {
        const bool plays = stage.core.ActiveOutput() == OutputKind::WasapiExclusive && stage.Playing() == device;
        return plays && stage.world.alone == std::vector<std::string>{std::string(device)} && stage.world.held.size() == 1;
    }
    [[nodiscard]] bool SharedInItsPlace(const Stage& stage, const std::string_view device)
    {
        const bool asked = stage.core.RequestedOutput() == OutputKind::WasapiExclusive;
        const bool plays = stage.core.ActiveOutput() == OutputKind::Wasapi && stage.Playing() == device;
        return asked && plays && stage.world.alone.empty() && stage.world.held.size() == 1;
    }

    void ADeviceIsHeldAloneAndLetGo()
    {
        Stage stage({"Speakers", "Headphones"});
        const std::uint64_t before = stage.core.Clock();
        Expect(stage.core.SetOutput(OutputKind::WasapiExclusive), "hold the device alone");
        Require(HeldAlone(stage, "Speakers") && stage.core.RequestedOutput() == OutputKind::WasapiExclusive,
                "The device asked for alone must be held alone, after the shared stream let go of it.");
        stage.Run(50);
        Require(stage.Recorded("held alone") && stage.core.ExclusiveHeld(), "The records must say that the device is held alone.");
        stage.RequireTimeline(before, "when the device is taken alone");
        stage.RequireMixedAsBefore("the device was taken alone");

        // The block and the device change while it is held alone.
        Expect(stage.core.SetBlockFrames(Block * 2), "another block length on a device held alone");
        Require(stage.core.Stream().blockFrames == Block * 2 && HeldAlone(stage, "Speakers"), "The new block must play on the device held alone.");
        Expect(stage.core.SetDevice(1), "hold another device alone");
        Require(HeldAlone(stage, "Headphones"), "The other device must be held alone, and the first let go.");

        // The program lets go: shared plays the same device and the request stays.
        Expect(stage.core.SetExclusiveHeld(false), "let go of the device");
        Require(SharedInItsPlace(stage, "Headphones") && !stage.core.ExclusiveHeld(), "Let go, the device must play shared with the request kept.");
        // While it is let go nothing takes it: a change is the shared stream's.
        Expect(stage.core.SetBlockFrames(Block), "another block length while the device is let go");
        Require(SharedInItsPlace(stage, "Headphones") && stage.core.Stream().blockFrames == Block, "A change while let go must stay shared.");
        stage.world.Set({"Headphones", "Speakers", "Monitor"});
        stage.Run(700);
        Require(SharedInItsPlace(stage, "Headphones"), "Nothing may take the device while the program lets go of it.");
        Expect(stage.core.SetExclusiveHeld(true), "take the device again");
        Require(HeldAlone(stage, "Headphones") && stage.core.Stream().blockFrames == Block, "Taken again, the device must be held alone as it was asked.");
        stage.RequireTimeline(before, "held, let go and held again");
        stage.RequireMixedAsBefore("the device was held, let go and held again");

        // Shared by request: the device is let go for good. Holding is only remembered with another output asked for.
        Expect(stage.core.SetOutput(OutputKind::Wasapi), "back to shared");
        Require(stage.core.RequestedOutput() == OutputKind::Wasapi && stage.core.ActiveOutput() == OutputKind::Wasapi && stage.world.alone.empty(),
                "Shared asked for, nothing is held alone.");
        const std::size_t opens = stage.world.opened.size();
        Expect(stage.core.SetExclusiveHeld(false), "let go with shared asked for");
        Expect(stage.core.SetOutput(OutputKind::WasapiExclusive), "ask for the device alone while it is let go");
        Require(SharedInItsPlace(stage, "Headphones") && stage.world.opened.size() == opens, "Asked for while let go, shared plays on and nothing opens.");
        Expect(stage.core.SetExclusiveHeld(true), "take it");
        Require(HeldAlone(stage, "Headphones"), "Taken, the device must be held alone.");

        // Stress: held and let go 60 times in a row, without a frame in between. One stream at a time, the sound lives.
        for (int round = 0; round < 60; ++round)
        {
            Expect(stage.core.SetExclusiveHeld(round % 2 != 0), "hold and let go in quick succession");
            Require(stage.world.held.size() == 1, "One stream must hold the device at a time.");
        }
        Require(HeldAlone(stage, "Headphones"), "After the last take the device must be held alone.");
        stage.RequireTimeline(before, "after 60 changes of hold");
        stage.RequireMixedAsBefore("the device was held and let go 60 times");
    }

    // The system's default device changes while a device is held alone and none was chosen.
    void TheDefaultDeviceIsFollowedAlone()
    {
        Stage stage({"Speakers", "Headphones"}, OutputKind::WasapiExclusive);
        const std::uint64_t before = stage.core.Clock();
        stage.world.Set({"Headphones", "Speakers"});
        stage.Run(50);
        Require(HeldAlone(stage, "Headphones"), "The new default device must be held alone.");
        // A new default that cannot be held alone plays shared.
        stage.world.notAlone = "Speakers";
        stage.world.Set({"Speakers", "Headphones"});
        stage.Run(50);
        Require(SharedInItsPlace(stage, "Speakers"), "A default device that cannot be held alone must play shared.");
        // What stands in follows the default as it is: it does not try to hold the next one by itself.
        stage.world.Set({"Headphones", "Speakers"});
        stage.Run(50);
        Require(SharedInItsPlace(stage, "Headphones"), "The shared stream that stands in must follow the default device, shared.");
        Expect(stage.core.SetExclusiveHeld(true), "take it");
        Require(HeldAlone(stage, "Headphones"), "Asked, the default device must be held alone.");
        stage.RequireTimeline(before, "through the changes of the default device");
        stage.RequireMixedAsBefore("the default device changed under a device held alone");
    }

    void SharedPlaysForADeviceThatCannotBeHeld()
    {
        Stage stage({"Speakers", "Headphones"});
        const std::uint64_t before = stage.core.Clock();
        stage.world.aloneRefused = "The device's settings forbid it.";
        Expect(stage.core.SetOutput(OutputKind::WasapiExclusive), "ask for a device that cannot be held alone");
        Require(SharedInItsPlace(stage, "Speakers"), "Shared must play in place of a device that cannot be held alone.");
        stage.Run(50);
        Require(stage.Recorded("could not be held alone (The device's settings forbid it.)"), "The records must say why the device is not held alone.");
        stage.RequireTimeline(before, "when the device cannot be held");
        stage.RequireMixedAsBefore("the device could not be held alone");

        // The core does not try again by itself: every try is a gap in the sound that is heard.
        const std::size_t asked = stage.world.requests.size();
        stage.world.Set({"Speakers", "Headphones", "Monitor"});
        stage.Run(700);
        Require(stage.world.requests.size() == asked && SharedInItsPlace(stage, "Speakers"), "Nothing may be opened again unasked while shared stands in.");
        // A change by the program tries again, and the shared stream takes the change when the device still cannot be held.
        Expect(stage.core.SetBlockFrames(Block * 2), "another block length while shared stands in");
        Require(SharedInItsPlace(stage, "Speakers") && stage.core.Stream().blockFrames == Block * 2, "The shared stream must take the new block.");
        Require(stage.world.requests.size() > asked + 1, "A change by the program must try the device alone again.");
        Expect(stage.core.SetDevice(1), "another device while shared stands in");
        Require(SharedInItsPlace(stage, "Headphones"), "The shared stream must go to the device asked for.");

        // Once it can be held, the next ask takes it, with what was asked meanwhile.
        stage.world.aloneRefused.reset();
        Expect(stage.core.SetOutput(OutputKind::WasapiExclusive), "ask again");
        Require(HeldAlone(stage, "Headphones") && stage.core.Stream().blockFrames == Block * 2, "Asked again, the device must be held alone.");
        // Another device that cannot be held, chosen while one is held: shared plays that one. Back: held again.
        stage.world.notAlone = "Speakers";
        Expect(stage.core.SetDevice(0), "a device that takes no format alone");
        Require(SharedInItsPlace(stage, "Speakers"), "A device that cannot be held alone must play shared.");
        Expect(stage.core.SetDevice(1), "back to the device that can");
        Require(HeldAlone(stage, "Headphones"), "The device that can be held alone must be held again.");
        stage.RequireTimeline(before, "through every stand-in");
        stage.RequireMixedAsBefore("shared stood in and gave way");

        // Asked for from the start: held when it can be, shared when it cannot. A core starts either way.
        Stage held({"Speakers"}, OutputKind::WasapiExclusive);
        Require(HeldAlone(held, "Speakers"), "Asked for at the start, the device must be held alone.");
        Stage refused({"Speakers"}, OutputKind::WasapiExclusive, "Another program holds the device.");
        Require(SharedInItsPlace(refused, "Speakers") && refused.SoundLives(), "At the start too shared plays for a device that cannot be held.");
    }

    // Start with a device asked for (SystemSettings::device): the first stream opens on it. The default device is
    // never opened on the way, which would cut whatever else plays there when the device is held alone.
    void AChosenDeviceIsTheFirstToOpen()
    {
        for (const OutputKind kind : {OutputKind::Wasapi, OutputKind::WasapiExclusive})
        {
            const bool alone = kind == OutputKind::WasapiExclusive;
            const std::string name = alone ? "held alone" : "shared";
            Stage stage({"Speakers", "Headphones", "Monitor"}, Beginning{.output = kind, .device = 1});
            Require(stage.world.opened == std::vector<std::string>{"Headphones"} && stage.world.openedKinds == std::vector<OutputKind>{kind},
                    "Started on a chosen device (" + name + "), that device alone must have opened, once.");
            Require(stage.world.requests.size() == 1 && stage.world.requests.front().deviceIndex == 1 && stage.world.closes == 0,
                    "Nothing but the chosen device may be asked to open (" + name + ").");
            Require(stage.Playing() == "Headphones" && stage.core.ActiveOutput() == kind, "The chosen device must play (" + name + ").");
            Require(!alone || HeldAlone(stage, "Headphones"), "The chosen device must be held alone.");
            const auto playingLines = std::ranges::count_if(stage.records, [](const std::string& line) { return line.find("playing on") != std::string::npos; });
            Require(playingLines == 1 && stage.Recorded("playing on Headphones"), "The records must name the stream once (" + name + ").");
            Require(!stage.Recorded("while the output changed") && !stage.Recorded("could not be held alone"),
                    "One stream opened: nothing passed between two, and nothing stood in (" + name + ").");
            // It is the chosen one: another default device changes nothing, and its place in the list is followed.
            stage.world.Set({"Monitor", "Speakers", "Headphones"});
            stage.Run(50);
            Require(stage.Playing() == "Headphones" && stage.core.Stream().deviceIndex == 2 && stage.world.opened.size() == 1,
                    "A device chosen at the start must stay when the default device changes (" + name + ").");
            Require(stage.SoundLives(), "The sound must play on the chosen device (" + name + ").");
        }

        // The default device, asked for by its place: it opens once and is the chosen one from then on.
        Stage pinned({"Speakers", "Headphones"}, Beginning{.output = OutputKind::WasapiExclusive, .device = 0});
        Require(pinned.world.opened == std::vector<std::string>{"Speakers"} && HeldAlone(pinned, "Speakers"), "The default device asked for by place must open once.");
        pinned.world.Set({"Headphones", "Speakers"});
        pinned.Run(50);
        Require(HeldAlone(pinned, "Speakers") && pinned.world.opened.size() == 1, "Asked for by place, the default device is the chosen one.");

        // A chosen device that cannot be held alone: shared plays it, and the default device is still left alone.
        Stage refused({"Speakers", "Headphones"},
                      Beginning{.output = OutputKind::WasapiExclusive, .device = 1, .notAlone = "Headphones"});
        Require(SharedInItsPlace(refused, "Headphones") && refused.world.opened == std::vector<std::string>{"Headphones"},
                "Shared must play a chosen device that cannot be held alone, and nothing else may open.");
        Require(std::ranges::all_of(refused.world.requests, [](const AudioOutputRequest& request) { return request.deviceIndex == 1; }),
                "Every open must ask for the chosen device.");
        Require(refused.Recorded("could not be held alone (The device takes no format alone.)"), "The records must say why the chosen device is not held alone.");
        Stage forbidden({"Speakers", "Headphones"},
                        Beginning{.output = OutputKind::WasapiExclusive, .aloneRefused = "The device's settings forbid it.", .device = 1});
        Require(SharedInItsPlace(forbidden, "Headphones") && forbidden.world.opened == std::vector<std::string>{"Headphones"},
                "With nothing to be held alone, shared must play the chosen device.");
    }

    // A world of steered devices and a core on it that has not started.
    struct Unstarted
    {
        explicit Unstarted(std::vector<std::string> names)
        {
            world.Set(std::move(names));
            world.changed = false;
            world.core = &core;
        }
        Unstarted(const Unstarted&) = delete;
        Unstarted& operator=(const Unstarted&) = delete;

        // Starts, and requires that the core refuses with `reason` and holds nothing afterwards.
        void RequireRefused(const Beginning& beginning, const std::string_view reason, const std::string& when)
        {
            const std::optional<std::string> failed = core.Start(SettingsOf(beginning));
            Require(failed == reason, "A start " + when + " must be refused with \"" + std::string(reason) + "\", not " +
                                          (failed ? "\"" + *failed + "\"" : std::string("started")) + ".");
            Require(!core.Running() && world.held.empty(), "A core that did not start " + when + " runs nothing and holds no device.");
            Require(core.Devices().empty() && core.ActiveOutput() == OutputKind::NoSound, "A core that did not start " + when + " has no stream.");
        }

        [[nodiscard]] bool AskedOnlyFor(const int device) const
        {
            return std::ranges::all_of(world.requests, [device](const AudioOutputRequest& request) { return request.deviceIndex == device; });
        }

        DeviceWorld world;
        SystemCore core{[this](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi || kind == OutputKind::WasapiExclusive)
                return std::make_unique<SteeredOutput>(world, kind);
            return CreateAudioOutput(kind);
        }};
    };

    // Start with a device asked for that is not in the list, or that does not open.
    void AStartOnADeviceThatIsNotThereIsRefused()
    {
        for (const OutputKind kind : {OutputKind::Wasapi, OutputKind::WasapiExclusive})
        {
            const std::string name = kind == OutputKind::WasapiExclusive ? " (held alone)" : " (shared)";
            Unstarted bare({"Speakers", "Headphones"});
            // A place the list does not have.
            bare.RequireRefused(Beginning{.output = kind, .device = 5}, "There is no output device 5.",
                                "on a place past the list" + name);
            bare.RequireRefused(Beginning{.output = kind, .device = -3}, "There is no output device -3.",
                                "on a place before the list" + name);
            // A device that does not open: the reason of the device asked for, and no other device was tried.
            bare.world.requests.clear();
            bare.world.opened.clear();
            bare.world.broken = "Headphones";
            bare.RequireRefused(Beginning{.output = kind, .device = 1}, "The device is broken.",
                                "on a device that does not open" + name);
            Require(bare.world.opened.empty() && !bare.world.requests.empty() && bare.AskedOnlyFor(1),
                    "When the chosen device does not open, no other device may be opened" + name + ".");
            // The same core starts once the device opens.
            bare.world.broken.clear();
            Expect(bare.core.Start(SettingsOf(Beginning{.output = kind, .device = 1})), "start after refusals");
            Require(bare.world.opened == std::vector<std::string>{"Headphones"} && bare.core.ActiveOutput() == kind,
                    "After refusals the chosen device must open, alone" + name + ".");

            // No devices at all: the output's own reason, as without a device asked for.
            Unstarted empty({});
            empty.RequireRefused(Beginning{.output = kind, .device = 0}, "There is no device to open.",
                                 "without devices" + name);
        }

        // An output without devices has none to choose from.
        Unstarted silent({"Speakers"});
        silent.RequireRefused(Beginning{.output = OutputKind::NoSound, .device = 0},
                              "This output has no devices to choose from.", "on NoSound with a device asked for");
        Require(silent.world.requests.empty(), "NoSound opens no device.");

        // Stress: 40 starts on a chosen device, shared and held alone in turn, each shut down or started over.
        Unstarted again({"Speakers", "Headphones", "Monitor"});
        constexpr int Starts = 40;
        for (int start = 0; start < Starts; ++start)
        {
            const OutputKind kind = start % 2 == 0 ? OutputKind::WasapiExclusive : OutputKind::Wasapi;
            Expect(again.core.Start(SettingsOf(Beginning{.output = kind, .device = 2})), "start again");
            Require(again.world.held == std::vector<std::string>{"Monitor"} && again.core.ActiveOutput() == kind, "One stream must hold the chosen device.");
            if (start % 4 >= 2)
                again.core.Shutdown();
        }
        again.core.Shutdown();
        Require(again.world.opened.size() == Starts && again.world.closes == Starts && again.world.held.empty(),
                "40 starts must open the chosen device 40 times and let go of it every time.");
        Require(std::ranges::all_of(again.world.opened, [](const std::string& opened) { return opened == "Monitor"; }) && again.AskedOnlyFor(2),
                "No start may open another device than the chosen one.");
    }

    void ADeviceHeldAloneThatIsLostIsNotTakenAgain()
    {
        Stage stage({"Speakers", "Headphones"}, OutputKind::WasapiExclusive);
        Expect(stage.core.SetDevice(1), "hold Headphones alone");
        Require(HeldAlone(stage, "Headphones"), "The chosen device must be held alone.");
        const std::uint64_t before = stage.core.Clock();

        // It is unplugged while it plays: shared goes on, on the default device.
        stage.world.Set({"Speakers"});
        stage.world.lost = "The device was removed.";
        stage.Run(50);
        Require(SharedInItsPlace(stage, "Speakers"), "After the device is lost shared must play on the default device.");
        Require(stage.Recorded("not taken again until the program asks"), "The records must say that the device is not taken again.");
        stage.RequireTimeline(before, "when the device held alone is lost");
        // It comes back, and the program changes the block: neither takes a device alone again.
        stage.world.Set({"Speakers", "Headphones"});
        stage.Run(700);
        Expect(stage.core.SetBlockFrames(Block * 2), "another block length after the loss");
        Require(SharedInItsPlace(stage, "Speakers"), "A lost device must not be taken again unasked.");
        // The program asks.
        Expect(stage.core.SetExclusiveHeld(true), "take a device alone again");
        Require(HeldAlone(stage, "Speakers"), "Asked, a device must be held alone again.");
        stage.RequireMixedAsBefore("a device held alone was lost and one was taken again");

        // Lost with nothing left that opens: NoSound stands in. When a device opens again shared plays; alone only when asked.
        stage.world.broken = "Speakers";
        stage.world.lost = "The device was taken away.";
        stage.Run(50);
        Require(stage.core.ActiveOutput() == OutputKind::NoSound && stage.core.RequestedOutput() == OutputKind::WasapiExclusive && stage.world.held.empty(),
                "With nothing to play on NoSound must stand in, the request kept.");
        stage.world.broken.clear();
        stage.Run(700);
        Require(SharedInItsPlace(stage, "Speakers"), "A device that opens again after the loss must play shared.");
        Expect(stage.core.SetOutput(OutputKind::WasapiExclusive), "ask for it alone");
        Require(HeldAlone(stage, "Speakers"), "Asked, the device must be held alone.");

        // A device that cannot be held, nor played shared: NoSound stands in, and its tries go alone first.
        Expect(stage.core.SetExclusiveHeld(false), "let go");
        stage.world.broken = "Speakers";
        stage.world.lost = "The device was taken away.";
        stage.Run(50);
        Require(stage.core.ActiveOutput() == OutputKind::NoSound, "NoSound must stand in for a shared stream that is lost.");
        Require(stage.core.SetExclusiveHeld(true).has_value() && stage.core.ExclusiveHeld(),
                "While nothing opens the reason must be told, and the hold remembered.");
        stage.world.broken.clear();
        stage.Run(700);
        Require(HeldAlone(stage, "Speakers"), "A try while NoSound stands in must take the device alone when the program holds it.");
        stage.RequireTimeline(before, "through every loss");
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
        stage.RequireMixedAsBefore("a device of another rate took over");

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
        stage.RequireMixedAsBefore(("the device changed " + std::to_string(stage.world.requests.size()) + " times").c_str());
    }

    // A device that takes 200 ms longer, as over Bluetooth. Everything is heard that much later on it, what a program plays
    // at once and what was scheduled alike, so nothing is made up for going there or coming back: each new stream only
    // waits for the buffer it fills.
    void ASlowerDeviceIsMixedAtTheSameTime()
    {
        Stage stage({"Speakers", "Bluetooth"});
        stage.world.slow = "Bluetooth";
        stage.world.slowFrames = Rate / 5;
        for (const int device : {1, 0})
        {
            Expect(stage.core.SetDevice(device), device == 1 ? "to the slow device" : "back to the fast device");
            stage.RequireMixedAsBefore(device == 1 ? "the slow device took over" : "the fast device took over again");
        }
        Require(stage.Recorded("frames early; it played silence while the timeline waited"), "The records must say that the output waited.");
        Require(!stage.Recorded("latency changed"), "Another device's latency is no change of latency.");

        // Back and forth without a pause in between.
        for (int change = 0; change < 20; ++change)
            Expect(stage.core.SetDevice(change % 2 == 0 ? 1 : 0), "between the slow and the fast device");
        stage.RequireMixedAsBefore("20 changes between a slow and a fast device");
    }

    // Devices whose first blocks come 2.5 ms late and tell a latency 2.5 ms too short, as WASAPI's may. A stream is set on
    // the line once more when it has played for a quarter of a second, so neither slow changes (each stream settled) nor
    // quick ones (none settled) move the sound, however many there are.
    void FirstBlocksDoNotAddUp()
    {
        Stage stage({"Speakers", "Headphones"});
        stage.Run(300);
        stage.world.guessError.store(FirstError, std::memory_order_relaxed);
        stage.world.firstLate.store(FirstError, std::memory_order_relaxed);
        constexpr int SlowChanges = 12;
        for (int change = 0; change < SlowChanges; ++change)
        {
            Expect(stage.core.SetDevice(change % 2 == 0 ? 1 : 0), "another device");
            stage.Run(500);
            if (change % 4 == 3)
                stage.RequireMixedAsBefore((std::to_string(change + 1) + " devices whose first blocks were late").c_str());
        }
        constexpr int QuickChanges = 30;
        for (int change = 0; change < QuickChanges; ++change)
        {
            Expect(stage.core.SetBlockFrames(change % 2 == 0 ? Block * 2 : Block), "another block length");
            stage.Run(change % 3 * 20);
        }
        stage.RequireMixedAsBefore("30 quick changes of the buffer");
        const std::int64_t moved = stage.Mixed(stage.world.mixedCount.load(std::memory_order_acquire) - FewBlocks) - stage.mixedAtFirst;
        std::cout << "First blocks off: after " << SlowChanges << " slow and " << QuickChanges << " quick changes the sound is mixed "
                  << moved << " frames from when it was.\n";
    }

    // A stream that turns out to be early once it has settled waits in the middle of playing. The clock's epoch must move
    // then: what an estimate remembers of the blocks before the wait would keep it ahead by the wait.
    void AWaitInAStreamBeginsANewEpoch()
    {
        Stage stage({"Speakers", "Headphones"});
        stage.Run(400);
        // 10 ms too late at first.
        stage.world.firstLate.store(Rate / 100, std::memory_order_relaxed);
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
        stage.RequireMixedAsBefore("a stream waited in the middle of playing");
    }

    // The device begins to take longer, then shorter, while its stream plays: it is noted and nothing is made up for.
    void AnotherLatencyWhilePlayingIsTakenAsItIs()
    {
        Stage stage({"Speakers"});
        stage.Run(400);
        const std::uint64_t epoch = stage.core.ClockEpoch();
        stage.world.shiftFrames.store(Rate / 80, std::memory_order_relaxed);
        stage.RequireMixedAsBefore("the device began to take longer");
        Require(stage.Recorded("the device's latency changed 1 times, by "), "The records must say that the latency changed.");
        stage.world.shiftFrames.store(-Rate / 200, std::memory_order_relaxed);
        stage.RequireMixedAsBefore("the device began to take less long");
        Require(stage.core.ClockEpoch() == epoch && !stage.Recorded("shifts on this stream"), "Neither skips nor waits.");
    }

    // The device takes fewer frames than their time while its stream plays, then more. A quarter of a second later the
    // timeline has skipped or waited, and the sound is mixed when it was. Its latency changes with it, as measured on a
    // real one, and that is not made up for.
    void AShiftWhilePlayingIsMadeUpFor()
    {
        Stage stage({"Speakers"});
        stage.Run(400);
        const std::size_t opens = stage.world.opened.size();
        constexpr std::int32_t NotTaken = Rate / 80;
        stage.world.notTaken.store(NotTaken, std::memory_order_relaxed);
        stage.world.shiftFrames.store(Rate / 125, std::memory_order_relaxed);
        stage.Run(100);
        const std::int64_t unanswered = stage.Mixed(stage.world.mixedCount.load(std::memory_order_acquire) - FewBlocks) - stage.mixedAtFirst;
        Require(std::abs(unanswered - NotTaken) <= MixedTolerance, "Until the check the sound is mixed as late as the device made it, not " +
                                                                       std::to_string(unanswered) + " frames.");
        stage.RequireMixedAsBefore("the device did not take all frames");
        Require(stage.Recorded("frames too few while it played; the timeline skipped them (1 shifts on this stream)"),
                "The records must say what was skipped and how often.");

        // The clock waits for the 480 frames the device takes too many, and its epoch moves.
        stage.Run(400);
        stage.world.notTaken.store(NotTaken - Rate / 100, std::memory_order_relaxed);
        Require(stage.TheEpochMovedWith("frames too many while it played; it played silence while the timeline waited (2 shifts on this stream)"),
                "The clock's epoch must move when the clock waited for a shift.");
        stage.RequireMixedAsBefore("the device took too many frames");
        Require(stage.world.opened.size() == opens && stage.SoundLives(), "A shift opens nothing and the sound goes on.");
    }

    // What another program's stream asks of its source: silence.
    class SilentSource final : public IAudioOutputSource
    {
    public:
        void Render(const AudioOutputBlock& block) noexcept override { std::ranges::fill(block.samples, 0.0F); }
    };

    // The real WASAPI output, with every block noted: when it was asked for and the clock as it left it.
    struct Listened
    {
        SystemCore* core{}; // style-allow(raw-pointer-member): the test's, set before the output starts
        std::vector<MixedBlock> blocks = std::vector<MixedBlock>(100000);
        std::atomic<std::size_t> count{};
        std::int64_t ticksPerSecond = TicksPerSecond();

        // When the timeline is mixed by the blocks from `from` on, in frames of system time.
        [[nodiscard]] double Line(const std::size_t from) const
        {
            const std::size_t noted = count.load(std::memory_order_acquire);
            Require(noted > from, "The device must have asked for blocks.");
            return MixedLine(std::span<const MixedBlock>(blocks).subspan(from, noted - from));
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
            if (count >= listened_.blocks.size())
                return;
            const std::int64_t ticks = block.performanceCounterTicks;
            listened_.blocks[count] =
                MixedBlock{.asked = ticks / listened_.ticksPerSecond * rate_ + ticks % listened_.ticksPerSecond * rate_ / listened_.ticksPerSecond,
                           .frames = block.frames,
                           .clock = listened_.core->Clock()};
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

        // A minute: the part with another program's stream waits for the audio engine twice.
        const std::vector<float> tone = Hum(static_cast<std::uint32_t>(Rate) * 60);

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
        // When the tone is mixed before anything changes, by the blocks of the last 200 ms.
        const std::size_t settled = listened.count.load(std::memory_order_acquire);
        static_cast<void>(pace(200));
        const double lineBefore = listened.Line(settled);
        // A millisecond: the half a settled stream is left off, and how promptly the thread wakes.
        const double tolerance = core.Stream().sampleRate / 1000.0;
        const auto requireMixedAsBefore = [&](const char* const when) {
            // Past the quarter of a second after which a stream is checked.
            static_cast<void>(pace(500));
            const std::size_t from = listened.count.load(std::memory_order_acquire);
            static_cast<void>(pace(200));
            const double moved = listened.Line(from) - lineBefore;
            std::cout << "  " << when << ": the tone is mixed " << moved << " frames from when it was\n";
            Require(std::abs(moved) <= tolerance, std::string("The tone must be mixed when it was before, ") + when + ": it moved by " +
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
        requireMixedAsBefore("after four changes of the buffer");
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
        requireMixedAsBefore("after the device's own block and the ends of its range");
        Expect(core.SetBlockFrames(128U), "the small buffer");
        requireMixedAsBefore("on the small buffer");
        const int other = static_cast<int>(core.Devices().size()) - 1;
        if (other > 0)
        {
            const std::optional<std::string> failed = core.SetDevice(other);
            std::cout << "  device " << other << ": " << (failed ? *failed : std::string("opened")) << '\n';
            static_cast<void>(pace(120));
            Expect(core.SetDevice(0), "back to the default device");
            requireMixedAsBefore("after another device");
        }
        Expect(core.SetOutput(OutputKind::NoSound), "to NoSound");
        static_cast<void>(pace(100));
        Expect(core.SetOutput(OutputKind::Automatic), "back to the device");
        Require(core.ActiveOutput() == OutputKind::Wasapi, "Automatic must open the device again.");
        requireMixedAsBefore("after NoSound");
        // Buffers in quick succession, without a frame in between.
        for (int change = 0; change < 12; ++change)
            Expect(core.SetBlockFrames(change % 2 == 0 ? 128U : 480U), "buffers in quick succession");
        report();

        Require(core.Mixer()->IsVoiceLive(voice), "The tone must have lived through every change.");
        Require(core.Stream().sampleRate == rate, "The rate must stay while the tone plays.");
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - timeBefore).count();
        const double moved = static_cast<double>(core.Clock() - clockBefore) / rate;
        std::cout << "  through the changes the clock moved " << moved << " s in " << seconds << " s\n";
        requireMixedAsBefore("after 12 buffers in quick succession");

        // Another program's stream on the same device, with blocks of 128 frames: opening it makes the audio engine
        // run at a shorter period, and some ten seconds after it closed the engine goes back. Both change the latency
        // of the stream that plays and may lose frames on the way; the timeline is mixed when it was.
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
            requireMixedAsBefore("with another stream of 128-frame blocks opened and closed");
            static_cast<void>(pace(11000));
            requireMixedAsBefore("11 s after it closed");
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
        ADeviceIsHeldAloneAndLetGo();
        TheDefaultDeviceIsFollowedAlone();
        SharedPlaysForADeviceThatCannotBeHeld();
        AChosenDeviceIsTheFirstToOpen();
        AStartOnADeviceThatIsNotThereIsRefused();
        ADeviceHeldAloneThatIsLostIsNotTakenAgain();
        ThePlayingRateIsKept();
        AKindWithoutAnOutputIsRefused();
        ChangesInQuickSuccession();
        ASlowerDeviceIsMixedAtTheSameTime();
        FirstBlocksDoNotAddUp();
        AWaitInAStreamBeginsANewEpoch();
        AnotherLatencyWhilePlayingIsTakenAsItIs();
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
