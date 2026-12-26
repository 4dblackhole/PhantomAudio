// The System as a program uses it: through PhantomAudio.h alone, on the Offline output, where every Update mixes one
// block on this thread.
#include "PhantomAudio.h"

#include "TestAllocations.h"
#include "TestTable.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

using namespace PhantomAudio;

namespace
{
    constexpr int Rate = 48000;
    constexpr std::uint32_t Block = 64;
    constexpr float Tolerance = 1.0e-6F;

    // What the observer was told of the block mixed last.
    struct Heard
    {
        std::vector<float> samples;
        std::uint32_t frames{};
        std::uint32_t channels{};
        std::uint64_t clock{};
        bool clockMoved{};
        int blocks{};
    };

    void Observe(void* const context, const BlockInfo& block) noexcept
    {
        Heard& heard = *static_cast<Heard*>(context);
        // Room for a block was made before the System started.
        const std::size_t count = std::min<std::size_t>(heard.samples.size(), static_cast<std::size_t>(block.frames) * block.channels);
        std::copy_n(block.samples, count, heard.samples.begin());
        heard.frames = block.frames;
        heard.channels = block.channels;
        heard.clock = block.clock;
        heard.clockMoved = block.clockMoved;
        ++heard.blocks;
    }

    void CountRelease(void* const owner) noexcept
    {
        ++*static_cast<int*>(owner);
    }

    // A stereo sound whose frame f is (f + 1) / 4096 on the left and its negative on the right.
    [[nodiscard]] std::vector<float> Ramp(const std::uint32_t frames)
    {
        std::vector<float> samples(static_cast<std::size_t>(frames) * 2);
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            samples[static_cast<std::size_t>(frame) * 2] = static_cast<float>(frame + 1) / 4096.0F;
            samples[static_cast<std::size_t>(frame) * 2 + 1] = -static_cast<float>(frame + 1) / 4096.0F;
        }
        return samples;
    }

    [[nodiscard]] PcmMemory Of(const std::vector<float>& samples, int& released) noexcept
    {
        return PcmMemory{.samples = samples.data(),
                         .frames = samples.size() / 2,
                         .channels = 2,
                         .sampleRate = static_cast<std::uint32_t>(Rate),
                         .release = &CountRelease,
                         .owner = &released};
    }

    // Whether the block heard last is the sound's frames from `first` on.
    [[nodiscard]] bool HeardFrom(const Heard& heard, const std::vector<float>& sound, const std::uint32_t first)
    {
        for (std::size_t sample = 0; sample < heard.samples.size(); ++sample)
        {
            if (std::abs(heard.samples[sample] - sound[static_cast<std::size_t>(first) * 2 + sample]) > Tolerance)
                return false;
        }
        return true;
    }

    [[nodiscard]] bool Silent(const Heard& heard)
    {
        return std::ranges::all_of(heard.samples, [](const float sample) { return sample == 0.0F; });
    }

    [[nodiscard]] Config OfflineConfig(Heard& heard) noexcept
    {
        Config config;
        config.output = OutputKind::Offline;
        config.sampleRate = Rate;
        config.blockFrames = Block;
        config.limits.voices = 4;
        config.observer = &Observe;
        config.observerContext = &heard;
        return config;
    }

    [[nodiscard]] bool Says(const char* const failure, const std::string_view text)
    {
        return failure != nullptr && std::string_view(failure).find(text) != std::string_view::npos;
    }

    void StartsAndTellsItsStream(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 1.0F);
        System system;
        check(!system.Running() && system.Clock() == 0, "a System that was not started does not run");
        check(Says(system.SetBlockFrames(128).failure, "not running"), "a System that does not run refuses a change with a reason");
        const std::uint64_t epoch = system.ClockEpoch();
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        const StreamInfo stream = system.Stream();
        check(system.Running() && stream.kind == OutputKind::Offline, "the stream that plays is Offline");
        check(stream.sampleRate == Rate && stream.blockFrames == Block, "the stream has the rate and the block asked for");
        check(stream.device == NoDevice && !stream.realTime, "Offline has no device and does not follow the system clock");
        check(system.DeviceCount() == 0 && system.Device(0).name == nullptr, "Offline lists no device");
        check(system.RequestedOutput() == OutputKind::Offline && system.RequestedSampleRate() == Rate, "the requests are kept");
        check(system.ClockEpoch() != epoch, "a started stream begins a new epoch of the clock");

        system.Update();
        check(heard.blocks == 1 && heard.frames == Block && heard.channels == 2, "every Update mixes one block and tells the observer");
        check(heard.clock == Block && heard.clockMoved && system.Clock() == Block, "the clock counts the frames mixed");
        check(Silent(heard), "with no voice the block is silence");

        check(Says(system.SetSampleRate(1).failure, "8000..192000"), "a rate out of range is refused with its reason");
        Config config = OfflineConfig(heard);
        config.output = OutputKind::Asio;
        check(Says(system.Start(config).failure, "ASIO") && !system.Running(), "a kind without an output is refused by name");
        check(system.Start(OfflineConfig(heard)).failure == nullptr && system.Clock() == 0, "a System starts again, with a new clock");
    }

    void PlaysASoundFromMemory(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        const std::vector<float> ramp = Ramp(Block * 8);
        int released = 0;
        System system;
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        const Made<SoundId> sound = system.CreateSound(Of(ramp, released));
        check(sound.failure == nullptr, "a sound is made from memory");

        // At a clock value: two blocks of silence, then the sound from its first frame.
        VoiceStart start;
        start.startClock = Block * 2;
        const Made<VoiceId> voice = system.Play(sound.id, start);
        check(voice.failure == nullptr && system.IsPlaying(voice.id) && system.LiveVoices() == 1, "the sound plays");
        system.Update();
        system.Update();
        check(Silent(heard), "a voice does not sound before its start clock");
        system.Update();
        check(HeardFrom(heard, ramp, 0), "at its start clock the voice plays the sound's first frames, unchanged");
        system.Update();
        check(HeardFrom(heard, ramp, Block), "and goes on with the next");

        // From a frame of the sound, at once.
        VoiceStart later;
        later.startFrame = Block * 4;
        const Made<VoiceId> restarted = system.Restart(voice.id, later);
        check(restarted.failure == nullptr && !(restarted.id == voice.id), "a restart gives the voice a new key");
        check(!system.IsPlaying(voice.id) && system.IsPlaying(restarted.id), "the old key is stale");

        // To the end: the voice ends by itself and its key goes stale.
        for (int update = 0; update < 16 && system.IsPlaying(restarted.id); ++update)
            system.Update();
        check(!system.IsPlaying(restarted.id) && system.LiveVoices() == 0, "a voice ends with its sound");
        check(system.Restart(restarted.id, later).failure != nullptr, "a voice that ended is not restarted");
        check(released == 0, "the sound is the program's to release");

        // Released while it plays: the memory is let go once the voice has ended, not before.
        const Made<VoiceId> last = system.Play(sound.id, VoiceStart{});
        check(last.failure == nullptr, "the sound plays again");
        system.Update();
        system.ReleaseSound(sound.id);
        check(released == 0, "a voice that fades out still reads the sound");
        check(Says(system.Play(sound.id, VoiceStart{}).failure, "released"), "a released sound is not played");
        for (int update = 0; update < 16 && released == 0; ++update)
            system.Update();
        check(released == 1 && !system.IsPlaying(last.id), "the memory is released once, after the last voice ended");
        system.ReleaseSound(sound.id);
        system.Shutdown();
        check(released == 1, "it is not released a second time");
    }

    void RefusesWhatItCannotPlay(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        const std::vector<float> ramp = Ramp(Block);
        int released = 0;
        System system;
        check(Says(system.CreateSound(Of(ramp, released)).failure, "not running"), "a System that does not run makes no sound");
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        PcmMemory none = Of(ramp, released);
        none.channels = 0;
        check(system.CreateSound(none).failure != nullptr, "a sound without channels is refused");
        PcmMemory empty = Of(ramp, released);
        empty.frames = 0;
        check(system.CreateSound(empty).failure != nullptr, "a sound without frames is refused");
        check(released == 0, "a refused sound stays the program's");

        // More voices than the System was started with.
        const Made<SoundId> sound = system.CreateSound(Of(ramp, released));
        int played = 0;
        for (int voice = 0; voice < 8; ++voice)
            played += system.Play(sound.id, VoiceStart{}).failure == nullptr ? 1 : 0;
        check(played == 4, "no more voices play than the limit");

        system.Shutdown();
        check(released == 1, "shutting down releases the sounds that are left");
        check(!system.Running() && system.LiveVoices() == 0, "nothing plays after the shutdown");
        check(Says(system.Play(sound.id, VoiceStart{}).failure, "not running"), "and nothing is played");
    }

    void BusesShapeTheirVoices(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        const std::vector<float> ramp = Ramp(Block * 64);
        int released = 0;
        System system;
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        const Made<SoundId> sound = system.CreateSound(Of(ramp, released));
        const Made<BusId> bus = system.CreateBus(BusId{});
        check(bus.failure == nullptr && !(bus.id == BusId{}), "a bus is made under the master");
        VoiceStart start;
        start.bus = bus.id;
        const Made<VoiceId> voice = system.Play(sound.id, start);
        check(voice.failure == nullptr, "a voice plays into the bus");
        system.Update();
        check(HeardFrom(heard, ramp, 0), "an untouched bus changes nothing");

        check(system.SetBusMuted(bus.id, true).failure == nullptr, "the bus is muted");
        // The mute arrives over a ramp of a few frames.
        for (int update = 0; update < 4; ++update)
            system.Update();
        check(Silent(heard) && system.IsPlaying(voice.id), "a muted bus is silent while its voice goes on");
        check(system.SetBusMuted(bus.id, false).failure == nullptr && system.SetBusVolume(bus.id, 0.5F).failure == nullptr, "and heard again, at half");
        for (int update = 0; update < 4; ++update)
            system.Update();
        const std::uint32_t frame = static_cast<std::uint32_t>(system.Clock()) - Block;
        check(std::abs(heard.samples[0] - ramp[static_cast<std::size_t>(frame) * 2] * 0.5F) <= Tolerance, "the bus's volume scales its voices");

        check(system.SetPaused(voice.id, true).failure == nullptr, "the voice is paused");
        for (int update = 0; update < 4; ++update)
            system.Update();
        check(Silent(heard) && system.IsPlaying(voice.id), "a paused voice is silent and keeps its place");
        system.Stop(voice.id);
        for (int update = 0; update < 4 && system.IsPlaying(voice.id); ++update)
            system.Update();
        check(!system.IsPlaying(voice.id), "a stopped voice ends");
        system.DestroyBus(bus.id);
        check(system.SetBusVolume(bus.id, 1.0F).failure != nullptr, "a destroyed bus is refused");
    }

    void EffectsChangeTheirBus(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        const std::vector<float> ramp = Ramp(Block * 64);
        int released = 0;
        System system;
        check(Says(system.AddEffect(BusId{}, EffectKind::LowPass).failure, "not running"), "a System that is not running has no effects");
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        const Made<SoundId> sound = system.CreateSound(Of(ramp, released));
        const Made<EffectId> effect = system.AddEffect(BusId{}, EffectKind::HighPass);
        check(effect.failure == nullptr, "an effect is added to the master");
        check(system.SetEffectParameter(effect.id, EffectParameter::CutoffHz, 20000.0F).failure == nullptr, "its cutoff is set");
        check(system.SetEffectParameter(effect.id, EffectParameter::WetDecibels, 0.0F).failure != nullptr, "it has no wet level");
        check(system.Play(sound.id, VoiceStart{}).failure == nullptr, "a voice plays");
        for (int update = 0; update < 8; ++update)
            system.Update();
        check(std::abs(heard.samples[0]) < ramp[static_cast<std::size_t>(Block) * 7 * 2] * 0.1F, "a high-pass takes the slow ramp away");
        check(system.SetEffectBypassed(effect.id, true).failure == nullptr, "it is bypassed");
        for (int update = 0; update < 4; ++update)
            system.Update();
        check(HeardFrom(heard, ramp, static_cast<std::uint32_t>(system.Clock()) - Block), "and the ramp is heard as it is");
        system.RemoveEffect(effect.id);
        check(system.SetEffectBypassed(effect.id, false).failure != nullptr, "a removed effect is refused");
        check(system.AddEffect(BusId{7, 7}, EffectKind::Reverb).failure != nullptr, "so is a bus that is not there");
    }

    void TheOutputsOwnBlockAndTheDefaultDevice(Checks& check)
    {
        System system;
        Config config;
        config.output = OutputKind::NoSound;
        config.sampleRate = Rate;
        config.blockFrames = DeviceBlock;
        check(system.Start(config).failure == nullptr, "NoSound starts without a block length");
        const StreamInfo own = system.Stream();
        check(own.deviceBlockFrames > 0 && own.blockFrames == own.deviceBlockFrames, "DeviceBlock opens the output's own block");
        // An output without a device paces itself and takes whatever it is asked for.
        check(own.leastBlockFrames == 1 && own.blockStepFrames == 1 && own.mostBlockFrames > own.deviceBlockFrames,
              "the stream tells the block lengths that open as asked for");
        check(system.SetBlockFrames(Block / 4).failure == nullptr && system.Stream().blockFrames == Block / 4,
              "a length asked for opens");
        check(system.Stream().deviceBlockFrames == own.deviceBlockFrames, "and the output's own block is still told");
        check(system.SetBlockFrames(DeviceBlock).failure == nullptr && system.Stream().blockFrames == own.deviceBlockFrames,
              "DeviceBlock goes back to the output's own block");
        // NoDevice lets go of a choice; with none made, and no devices, it has nothing to do.
        check(system.SetDevice(NoDevice).failure == nullptr, "following the default device with nothing chosen is no failure");
        check(Says(system.SetDevice(0).failure, "no devices"), "an output without devices refuses a choice with a reason");
        system.Shutdown();
        check(Says(system.SetDevice(NoDevice).failure, "not running"), "a System that does not run refuses it with a reason");
    }

    void AChangeOfStreamKeepsTheClock(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        System system;
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        system.Update();
        const std::uint64_t epoch = system.ClockEpoch();
        check(!system.CorrectsDrift(), "drift is not corrected unless the program asks for it");
        system.SetCorrectsDrift(true);
        check(system.CorrectsDrift(), "the program can ask for it while it plays");
        check(system.SetBlockFrames(Block / 2).failure == nullptr, "another block length");
        check(system.CorrectsDrift(), "and a new stream keeps what was asked for");
        check(system.Stream().blockFrames == Block / 2 && system.Clock() == Block, "the new stream plays on the same clock");
        check(system.ClockEpoch() != epoch, "and begins a new epoch of it");
        system.Update();
        check(heard.frames == Block / 2 && system.Clock() == Block + Block / 2, "the clock goes on by the new blocks");
        // Offline has nothing to record; the calls must do no harm, with a sink and without one.
        int lines = 0;
        system.TakeRecords([](void* const context, const char*) { ++*static_cast<int*>(context); }, &lines);
        system.TakeRecords(nullptr, nullptr);
    }

    // The clock counts frames at the mixer's rate, so it is 0 again when that rate changes and at no other time.
    void TheClockStartsOverOnlyWithTheRate(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        const std::vector<float> ramp = Ramp(Block * 64);
        int released = 0;
        System system;
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        const Made<BusId> bus = system.CreateBus(BusId{});
        const Made<SoundId> sound = system.CreateSound(Of(ramp, released));
        const Made<VoiceId> voice = system.Play(sound.id, VoiceStart{});
        check(bus.failure == nullptr && voice.failure == nullptr, "a bus and a voice");
        system.Update();
        system.Update();

        check(system.SetSampleRate(Rate).failure == nullptr, "the rate the mixer has already");
        check(system.Clock() == Block * 2 && system.IsPlaying(voice.id), "leaves the clock and the voices as they are");

        const std::uint64_t epoch = system.ClockEpoch();
        check(system.SetSampleRate(Rate / 2).failure == nullptr && system.Stream().sampleRate == Rate / 2, "another rate");
        check(system.Clock() == 0 && system.ClockEpoch() != epoch, "starts the clock at 0, in a new epoch");
        check(!system.IsPlaying(voice.id) && system.LiveVoices() == 0, "and ends every voice");
        check(system.SetBusVolume(bus.id, 0.5F).failure == nullptr, "buses stay");
        const Made<VoiceId> again = system.Play(sound.id, VoiceStart{});
        check(again.failure == nullptr && released == 0, "and so do sounds");
        system.Update();
        check(system.Clock() == Block, "the clock counts the new rate's frames");
    }

    // What every block goes through (the handover, the mixer, the observer) and what Update does around it.
    void ABlockAsksNothingOfTheHeap(Checks& check)
    {
        Heard heard;
        heard.samples.assign(static_cast<std::size_t>(Block) * 2, 0.0F);
        const std::vector<float> ramp = Ramp(Block * 64);
        int released = 0;
        System system;
        check(system.Start(OfflineConfig(heard)).failure == nullptr, "Offline starts");
        const Made<SoundId> sound = system.CreateSound(Of(ramp, released));
        const Made<BusId> bus = system.CreateBus(BusId{});
        VoiceStart start;
        start.bus = bus.id;
        const Made<VoiceId> voice = system.Play(sound.id, start);
        system.Update();
        std::size_t asked = 0;
        {
            const AllocationWatch watch;
            for (int update = 0; update < 16; ++update)
            {
                // Changes go through the mixer's command queue, which has its room from the start.
                static_cast<void>(system.SetVolume(voice.id, update % 2 == 0 ? 0.5F : 1.0F));
                static_cast<void>(system.SetBusVolume(bus.id, 0.75F));
                system.Update();
            }
            asked = watch.Count();
        }
        check(asked == 0, "mixing blocks, with changes on the way, asks nothing of the heap");
        check(system.IsPlaying(voice.id) && heard.blocks == 17, "and the voice played through them");
    }
} // namespace

int TestSystem()
{
    Checks check;
    StartsAndTellsItsStream(check);
    PlaysASoundFromMemory(check);
    RefusesWhatItCannotPlay(check);
    BusesShapeTheirVoices(check);
    EffectsChangeTheirBus(check);
    AChangeOfStreamKeepsTheClock(check);
    TheOutputsOwnBlockAndTheDefaultDevice(check);
    TheClockStartsOverOnlyWithTheRate(check);
    ABlockAsksNothingOfTheHeap(check);
    return check.Failures();
}
