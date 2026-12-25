#include "AudioMixerTests.h"
#include "MixerTestSupport.h"
#include "Mixer/AudioMixer.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

using namespace PhantomAudio;

namespace
{
    int failureCount = 0;

    void Check(const bool condition, const std::string_view description)
    {
        if (!condition)
        {
            ++failureCount;
            std::cerr << "FAILED: " << description << '\n';
        }
    }

    constexpr int Rate = 48000;
    constexpr std::uint32_t Block = 256;
    constexpr float IndexScale = 1.0F / 65536.0F;

    // A stereo signal whose samples say which frame they are: frame f is (f + 1) / 65536 on the left and its
    // negative on the right, both exact in float.
    std::vector<float> IndexSignal(const std::size_t frames)
    {
        std::vector<float> samples(frames * 2);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            samples[frame * 2] = static_cast<float>(frame + 1) * IndexScale;
            samples[frame * 2 + 1] = -samples[frame * 2];
        }
        return samples;
    }

    std::vector<float> Constant(const std::size_t frames, const std::uint32_t channels, const float value)
    {
        return std::vector<float>(frames * channels, value);
    }

    std::vector<float> Sine(const std::size_t frames, const std::uint32_t channels, const double frequency, const double rate)
    {
        std::vector<float> samples(frames * channels);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto value = static_cast<float>(std::sin(2.0 * std::numbers::pi * frequency * static_cast<double>(frame) / rate));
            for (std::uint32_t channel = 0; channel < channels; ++channel)
                samples[frame * channels + channel] = value;
        }
        return samples;
    }

    MixerVoiceStart StartOf(IMixerSource& source)
    {
        MixerVoiceStart start;
        start.source = &source;
        return start;
    }

    // Starts a voice that must start.
    MixerVoiceId MustStart(AudioMixer& mixer, const MixerVoiceStart& start, const std::string_view description)
    {
        const auto started = mixer.StartVoice(start);
        Check(std::holds_alternative<MixerVoiceId>(started), description);
        return std::holds_alternative<MixerVoiceId>(started) ? std::get<MixerVoiceId>(started) : MixerVoiceId{};
    }

    // Restarts a voice that must restart, and gives its new id.
    MixerVoiceId MustRestart(AudioMixer& mixer, const MixerVoiceId voice, const MixerVoiceStart& start, const std::string_view description)
    {
        const auto restarted = mixer.RestartVoice(voice, start);
        Check(std::holds_alternative<MixerVoiceId>(restarted), description);
        return std::holds_alternative<MixerVoiceId>(restarted) ? std::get<MixerVoiceId>(restarted) : voice;
    }

    MixerBusId MustCreateBus(AudioMixer& mixer, const MixerBusId parent, const std::string_view description)
    {
        const auto created = mixer.CreateBus(parent);
        Check(std::holds_alternative<MixerBusId>(created), description);
        return std::holds_alternative<MixerBusId>(created) ? std::get<MixerBusId>(created) : MixerBusId{};
    }

    [[nodiscard]] bool Near(const float value, const float expected, const float tolerance = 1e-6F)
    {
        return std::abs(value - expected) <= tolerance;
    }

    // Whether frames [begin, end) of `out` are the index signal from source frame `sourceFrame` on, scaled by `gain`.
    [[nodiscard]] bool IsIndexRun(const std::span<const float> out, const std::size_t begin, const std::size_t end,
                                  const std::size_t sourceFrame, const float gain = 1.0F)
    {
        for (std::size_t frame = begin; frame < end; ++frame)
        {
            const float expected = static_cast<float>(sourceFrame + (frame - begin) + 1) * IndexScale * gain;
            if (!Near(out[frame * 2], expected) || !Near(out[frame * 2 + 1], -expected))
                return false;
        }
        return true;
    }

    [[nodiscard]] bool IsSilent(const std::span<const float> out, const std::size_t begin, const std::size_t end)
    {
        for (std::size_t sample = begin * 2; sample < end * 2; ++sample)
        {
            if (out[sample] != 0.0F)
                return false;
        }
        return true;
    }

    [[nodiscard]] bool IsLevel(const std::span<const float> out, const std::size_t begin, const std::size_t end, const float level,
                               const float tolerance = 1e-6F)
    {
        for (std::size_t sample = begin * 2; sample < end * 2; ++sample)
        {
            if (!Near(out[sample], level, tolerance))
                return false;
        }
        return true;
    }

    void TestPlainPlayback()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(1000));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        Check(rig.mixer.IsVoiceLive(voice) && rig.mixer.LiveVoices() == 1, "a started voice is live");
        const std::vector<float> out = rig.RenderMany(Block, 5);
        Check(IsIndexRun(out, 0, 1000, 0), "a source at the mixer's rate is copied frame by frame from the next block");
        Check(IsSilent(out, 1000, Block * 5), "nothing plays after the source's last frame");
        Check(rig.mixer.Clock() == Block * 5, "the clock counts the frames mixed");
        Check(rig.mixer.IsVoiceLive(voice), "a voice stays live until Collect has seen its end");
        rig.mixer.Collect();
        Check(!rig.mixer.IsVoiceLive(voice) && rig.mixer.LiveVoices() == 0, "Collect sees the voice that ended");
        Check(rig.mixer.SetVoiceVolume(voice, 0.5F).has_value(), "changing a voice that ended gives a reason");
    }

    void TestStartAndEndClocks()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(4000));
        MixerVoiceStart start = StartOf(source);
        start.startClock = 300;
        start.endClock = 700;
        start.startFrame = 123;
        const MixerVoiceId voice = MustStart(rig.mixer, start, "a scheduled voice starts");
        const std::vector<float> out = rig.RenderMany(Block, 4);
        Check(IsSilent(out, 0, 300), "a voice is silent before its start clock");
        Check(IsIndexRun(out, 300, 700, 123), "a voice starts at its start clock's frame, from its start frame");
        Check(IsSilent(out, 700, Block * 4), "the frame at the end clock is the first one not played");
        rig.mixer.Collect();
        Check(!rig.mixer.IsVoiceLive(voice), "a voice ends at its end clock");

        // A start clock that is past: next block, from the start frame.
        MixerVoiceStart late = StartOf(source);
        late.startClock = 10;
        late.startFrame = 50;
        static_cast<void>(MustStart(rig.mixer, late, "a voice with a past start clock starts"));
        const std::span<const float> next = rig.Render(Block);
        Check(IsIndexRun(next, 0, Block, 50), "a past start clock starts with the next block from the start frame");
    }

    void TestVoiceDelay()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(4000));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        static_cast<void>(rig.Render(Block));
        Check(!rig.mixer.SetVoiceDelay(voice, 600, 900).has_value(), "a delay is accepted");
        const std::vector<float> out = rig.RenderMany(Block, 4);
        // out starts at clock 256.
        Check(IsSilent(out, 0, 600 - 256), "a delayed voice is silent until its new start clock");
        Check(IsIndexRun(out, 600 - 256, 900 - 256, 256), "a delayed voice goes on from the place it kept");
        Check(IsSilent(out, 900 - 256, Block * 4), "a delayed voice ends at its new end clock");
    }

    void TestVolumeRamp()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Constant(4000, 2, 0.5F));
        MixerVoiceStart start = StartOf(source);
        start.volume = 0.8F;
        const MixerVoiceId voice = MustStart(rig.mixer, start, "a voice starts");
        const std::span<const float> first = rig.Render(Block);
        Check(IsLevel(first, 0, Block, 0.4F), "a voice starts at its volume, without a ramp");
        Check(!rig.mixer.SetVoiceVolume(voice, 0.2F).has_value(), "a volume is accepted");
        const std::span<const float> second = rig.Render(Block);
        bool ramped = true;
        for (std::uint32_t frame = 0; frame < MixerRampFrames; ++frame)
        {
            const float gain = 0.8F + (0.2F - 0.8F) * static_cast<float>(frame + 1) / MixerRampFrames;
            ramped = ramped && Near(second[frame * 2], 0.5F * gain, 1e-5F);
        }
        Check(ramped, "a volume change is a straight ramp over MixerRampFrames");
        Check(IsLevel(second, MixerRampFrames, Block, 0.1F), "the volume stays at its target after the ramp");
        Check(rig.mixer.SetVoiceVolume(voice, std::nanf("")).has_value(), "a volume that is not a number is refused");
        Check(rig.mixer.SetVoicePitch(voice, 0.0F).has_value(), "a pitch of 0 is refused");
    }

    void TestPauseAndResume()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(8000));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        static_cast<void>(rig.Render(Block));
        Check(!rig.mixer.SetVoicePaused(voice, true).has_value(), "a pause is accepted");
        const std::vector<float> paused = rig.RenderMany(Block, 3);
        bool fadedOut = true;
        for (std::uint32_t frame = 0; frame < MixerRampFrames; ++frame)
        {
            const float gain = 1.0F - static_cast<float>(frame + 1) / MixerRampFrames;
            const float expected = static_cast<float>(Block + frame + 1) * IndexScale * gain;
            fadedOut = fadedOut && Near(paused[frame * 2], expected);
        }
        Check(fadedOut, "a pause fades the voice out over MixerRampFrames");
        Check(IsSilent(paused, MixerRampFrames, Block * 3), "a paused voice is silent");
        Check(rig.mixer.IsVoiceLive(voice), "a paused voice stays live");

        Check(!rig.mixer.SetVoicePaused(voice, false).has_value(), "a resume is accepted");
        const std::vector<float> resumed = rig.RenderMany(Block, 2);
        // The place the pause found, not where the fade-out ended.
        const std::size_t heldFrame = Block;
        bool fadedIn = true;
        for (std::uint32_t frame = 0; frame < MixerRampFrames; ++frame)
        {
            const float gain = static_cast<float>(frame + 1) / MixerRampFrames;
            const float expected = static_cast<float>(heldFrame + frame + 1) * IndexScale * gain;
            fadedIn = fadedIn && Near(resumed[frame * 2], expected);
        }
        Check(fadedIn, "a resumed voice fades in from the place the pause found it at");
        Check(IsIndexRun(resumed, MixerRampFrames, Block * 2, heldFrame + MixerRampFrames), "a resumed voice goes on without a gap");

        // Started paused: nothing until resumed, then from the start frame at once.
        MemoryMixerSource other(2, Rate, IndexSignal(2000));
        MixerRig second(Rate);
        MixerVoiceStart start = StartOf(other);
        start.paused = true;
        start.startFrame = 40;
        const MixerVoiceId held = MustStart(second.mixer, start, "a paused voice starts");
        Check(IsSilent(second.RenderMany(Block, 2), 0, Block * 2), "a voice started paused does not play");
        Check(!second.mixer.SetVoicePaused(held, false).has_value(), "a resume is accepted");
        Check(IsIndexRun(second.Render(Block), 0, Block, 40), "a voice started paused plays from its start frame at once when resumed");
    }

    void TestStopAndReuse()
    {
        MixerRig rig(Rate, AudioMixerLimits{.voices = 1});
        MemoryMixerSource source(2, Rate, IndexSignal(8000));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        static_cast<void>(rig.Render(Block));
        rig.mixer.StopVoice(voice);
        const std::span<const float> stopped = rig.Render(Block);
        Check(stopped[0] != 0.0F && IsSilent(stopped, MixerRampFrames, Block), "a stop fades the voice out over MixerRampFrames");
        MemoryMixerSource next(2, Rate, IndexSignal(2000));
        const MixerVoiceId reused = MustStart(rig.mixer, StartOf(next), "the slot of a stopped voice is used again");
        Check(!rig.mixer.IsVoiceLive(voice) && rig.mixer.IsVoiceLive(reused), "the old id names nothing once its slot is used again");
        Check(rig.mixer.SetVoiceVolume(voice, 0.0F).has_value(), "the old id cannot change the new voice");
        rig.mixer.StopVoice(voice);
        const std::vector<float> out = rig.RenderMany(Block, 2);
        Check(IsIndexRun(out, 0, Block * 2, 0), "stopping the old id leaves the new voice playing");

        // Stopped before it was ever heard: it ends without a ramp.
        MixerRig second(Rate, AudioMixerLimits{.voices = 1});
        MixerVoiceStart future = StartOf(source);
        future.startClock = 100000;
        const MixerVoiceId waiting = MustStart(second.mixer, future, "a voice that waits starts");
        second.mixer.StopVoice(waiting);
        static_cast<void>(second.Render(Block));
        second.mixer.Collect();
        Check(!second.mixer.IsVoiceLive(waiting), "a voice stopped while it waits ends at the next block");
    }

    void TestRestart()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(8000));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        static_cast<void>(rig.Render(Block));
        MixerVoiceStart again = StartOf(source);
        again.startFrame = 5000;
        const MixerVoiceId restarted = MustRestart(rig.mixer, voice, again, "a restart is accepted");
        Check(IsIndexRun(rig.Render(Block), 0, Block, 5000), "a restarted voice plays from its new start frame");
        Check(rig.mixer.IsVoiceLive(restarted) && rig.mixer.LiveVoices() == 1, "a restart keeps the one voice");
        Check(restarted.slot == voice.slot && !rig.mixer.IsVoiceLive(voice), "a restart gives the voice a new id in its slot");
        Check(rig.mixer.SetVoicePaused(voice, true).has_value(), "the id from before a restart controls nothing");
        again.startFrame = 8000;
        Check(std::holds_alternative<std::string>(rig.mixer.RestartVoice(restarted, again)), "a restart past the source's end is refused");
        MemoryMixerSource other(2, Rate, IndexSignal(8000));
        Check(std::holds_alternative<std::string>(rig.mixer.RestartVoice(restarted, StartOf(other))),
              "a restart with another source than the voice's is refused");
        Check(rig.mixer.IsVoiceLive(restarted), "a refused restart leaves the voice as it was");
    }

    // The mixer's thread ends a voice by itself, and the Client thread goes on taking it for live until Collect: a
    // restart in between is accepted, so it must sound. Every place of the source's end against the blocks.
    void TestRestartAroundTheEnd()
    {
        std::size_t accepted = 0, sounded = 0, refused = 0;
        for (std::uint32_t frames = 1; frames <= Block * 3; frames += 5)
        {
            for (std::uint32_t blocksBefore = 0; blocksBefore <= 4; ++blocksBefore)
            {
                MixerRig rig(Rate);
                MemoryMixerSource source(2, Rate, IndexSignal(frames));
                const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
                // No Collect: after frames / Block blocks the voice has ended in the mixer and is still live here.
                static_cast<void>(rig.RenderMany(Block, blocksBefore));
                const auto restarted = rig.mixer.RestartVoice(voice, StartOf(source));
                refused += std::holds_alternative<std::string>(restarted) ? 1 : 0;
                if (!std::holds_alternative<MixerVoiceId>(restarted))
                    continue;
                ++accepted;
                const std::span<const float> out = rig.Render(Block);
                const std::size_t heard = std::min<std::size_t>(frames, Block);
                sounded += IsIndexRun(out, 0, heard, 0) && IsSilent(out, heard, Block) ? 1 : 0;
            }
        }
        Check(refused == 0, "a restart before Collect saw the voice's end is accepted (" + std::to_string(refused) + " refused)");
        Check(accepted == sounded, "every accepted restart sounds from the start of the next block (" + std::to_string(sounded) + " of " +
                                       std::to_string(accepted) + ")");

        // Once Collect saw the end, the restart is refused and a new voice takes over.
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(100));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        static_cast<void>(rig.Render(Block));
        rig.mixer.Collect();
        Check(std::holds_alternative<std::string>(rig.mixer.RestartVoice(voice, StartOf(source))), "a restart after Collect saw the end is refused");
        static_cast<void>(MustStart(rig.mixer, StartOf(source), "a new voice starts in its place"));
        Check(IsIndexRun(rig.Render(Block), 0, 100, 0), "the new voice sounds");

        // A slot restarted again and again while Collect never runs, each sound ending by itself: nothing fills up,
        // every restart sounds and the last end is still seen.
        constexpr std::uint32_t Voices = 4;
        constexpr int Rounds = 3000;
        MixerRig crowded(Rate, AudioMixerLimits{.voices = Voices, .buses = 1});
        std::array<MixerVoiceId, Voices> voices{};
        for (MixerVoiceId& held : voices)
            held = MustStart(crowded.mixer, StartOf(source), "a voice starts");
        bool allSounded = true;
        for (int round = 0; round < Rounds && allSounded; ++round)
        {
            // Four voices of the same 100 frames: four times the signal.
            allSounded = IsIndexRun(crowded.Render(Block), 0, 100, 0, static_cast<float>(Voices));
            for (MixerVoiceId& held : voices)
            {
                const auto restarted = crowded.mixer.RestartVoice(held, StartOf(source));
                allSounded = allSounded && std::holds_alternative<MixerVoiceId>(restarted);
                held = allSounded ? std::get<MixerVoiceId>(restarted) : held;
            }
        }
        Check(allSounded, "voices restarted " + std::to_string(Rounds) + " times without a Collect sound every time");
        static_cast<void>(crowded.Render(Block));
        crowded.mixer.Collect();
        Check(crowded.mixer.LiveVoices() == 0, "their last ends are seen (" + std::to_string(crowded.mixer.LiveVoices()) + " live)");
        std::size_t startedAgain = 0;
        for (std::uint32_t slot = 0; slot < Voices; ++slot)
            startedAgain += std::holds_alternative<MixerVoiceId>(crowded.mixer.StartVoice(StartOf(source))) ? 1 : 0;
        Check(startedAgain == Voices, "and every slot is free again");
        Check(crowded.heapUses == 0, "restarting around the end uses no heap (" + std::to_string(crowded.heapUses) + " uses)");
    }

    // The largest difference between `out` (stereo, left side) and `expected(frame)` over frames [begin, end).
    template <class Expected>
    [[nodiscard]] double WorstError(const std::span<const float> out, const std::size_t begin, const std::size_t end, Expected expected)
    {
        double worst = 0.0;
        for (std::size_t frame = begin; frame < end; ++frame)
            worst = std::max(worst, std::abs(static_cast<double>(out[frame * 2]) - expected(frame)));
        return worst;
    }

    [[nodiscard]] double Peak(const std::span<const float> out, const std::size_t begin, const std::size_t end)
    {
        return WorstError(out, begin, end, [](std::size_t) { return 0.0; });
    }

    [[nodiscard]] double Decibels(const double amplitude)
    {
        return 20.0 * std::log10(std::max(amplitude, 1e-12));
    }

    // Frames at the start of a resampled voice left out of the comparison: the kernel reaches before the source there.
    constexpr std::size_t EdgeFrames = 64;

    void TestPitchAndResampling()
    {
        // Twice the pitch: twice as fast, an octave up.
        {
            MixerRig rig(Rate);
            MemoryMixerSource source(2, Rate, Sine(9600, 2, 1000.0, Rate));
            MixerVoiceStart start = StartOf(source);
            start.pitch = 2.0F;
            const MixerVoiceId voice = MustStart(rig.mixer, start, "a pitched voice starts");
            const std::vector<float> out = rig.RenderMany(Block, 20);
            const double error = WorstError(out, EdgeFrames, 4800 - EdgeFrames, [](const std::size_t frame) {
                return std::sin(2.0 * std::numbers::pi * 2000.0 * static_cast<double>(frame) / Rate);
            });
            Check(error < 1e-3, "a pitch of 2 plays the source twice as fast (error " + std::to_string(Decibels(error)) + " dB)");
            Check(IsSilent(out, 4800 + EdgeFrames, Block * 20), "a pitch of 2 ends the source in half the frames");
            rig.mixer.Collect();
            Check(!rig.mixer.IsVoiceLive(voice), "a pitched voice ends with its source");
        }
        // A 44100 Hz source in a 48000 Hz mix: the same tone, as long in time.
        for (const double frequency : {1000.0, 10000.0, 16000.0})
        {
            MixerRig rig(Rate);
            MemoryMixerSource source(2, 44100, Sine(44100, 2, frequency, 44100.0));
            static_cast<void>(MustStart(rig.mixer, StartOf(source), "a 44100 Hz voice starts"));
            const std::vector<float> out = rig.RenderMany(Block, 190);
            const double error = WorstError(out, EdgeFrames, 48000 - EdgeFrames, [frequency](const std::size_t frame) {
                return std::sin(2.0 * std::numbers::pi * frequency * static_cast<double>(frame) / Rate);
            });
            Check(error < 2e-3, "a 44100 Hz tone of " + std::to_string(static_cast<int>(frequency)) + " Hz is resampled to 48000 Hz (error " +
                                    std::to_string(Decibels(error)) + " dB)");
            std::cout << "mixer resampling: a full-scale " << frequency << " Hz tone from 44100 to 48000 Hz is off by at most " << Decibels(error)
                      << " dB\n";
            Check(IsSilent(out, 48000 + EdgeFrames, Block * 190), "a resampled source lasts as long as it did");
        }
        // A 96000 Hz source: what 48000 Hz cannot hold is filtered out, the rest passes.
        {
            MixerRig rig(Rate);
            MemoryMixerSource high(2, 96000, Sine(48000, 2, 36000.0, 96000.0));
            static_cast<void>(MustStart(rig.mixer, StartOf(high), "a 96000 Hz voice starts"));
            const std::vector<float> out = rig.RenderMany(Block, 40);
            const double leak = Peak(out, EdgeFrames, 10000);
            Check(leak < 2e-3, "a 36000 Hz tone does not fold into a 48000 Hz mix (leak " + std::to_string(Decibels(leak)) + " dB)");
            std::cout << "mixer resampling: a full-scale 36000 Hz tone from 96000 to 48000 Hz leaves at most " << Decibels(leak) << " dB\n";
        }
        {
            MixerRig rig(Rate);
            MemoryMixerSource low(2, 96000, Sine(48000, 2, 5000.0, 96000.0));
            static_cast<void>(MustStart(rig.mixer, StartOf(low), "a 96000 Hz voice starts"));
            const std::vector<float> out = rig.RenderMany(Block, 40);
            const double error = WorstError(out, EdgeFrames, 10000, [](const std::size_t frame) {
                return std::sin(2.0 * std::numbers::pi * 5000.0 * static_cast<double>(frame) / Rate);
            });
            Check(error < 2e-3, "a 5000 Hz tone passes from 96000 Hz to 48000 Hz (error " + std::to_string(Decibels(error)) + " dB)");
        }
        // A pitch change while playing keeps the place.
        {
            MixerRig rig(Rate);
            MemoryMixerSource source(2, Rate, Sine(48000, 2, 500.0, Rate));
            const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
            static_cast<void>(rig.RenderMany(Block, 4));
            Check(!rig.mixer.SetVoicePitch(voice, 0.5F).has_value(), "a pitch is accepted");
            const std::vector<float> out = rig.RenderMany(Block, 4);
            const double error = WorstError(out, 0, Block * 4, [](const std::size_t frame) {
                return std::sin(2.0 * std::numbers::pi * 500.0 * (1024.0 + static_cast<double>(frame) * 0.5) / Rate);
            });
            Check(error < 1e-3, "a pitch change goes on from the same place (error " + std::to_string(Decibels(error)) + " dB)");
        }
    }

    void TestChannelLayouts()
    {
        {
            MixerRig rig(Rate);
            MemoryMixerSource mono(1, Rate, Constant(1000, 1, 0.25F));
            static_cast<void>(MustStart(rig.mixer, StartOf(mono), "a mono voice starts"));
            Check(IsLevel(rig.Render(Block), 0, Block, 0.25F * 0.70710678F),
                  "a mono source plays on both sides at equal power");
        }
        {
            MixerRig rig(Rate);
            // Front left, front right, centre, low frequency, surround left, surround right.
            std::vector<float> samples;
            for (int frame = 0; frame < 1000; ++frame)
                samples.insert(samples.end(), {0.1F, 0.2F, 0.4F, 0.9F, 0.04F, 0.08F});
            MemoryMixerSource surround(6, Rate, std::move(samples));
            static_cast<void>(MustStart(rig.mixer, StartOf(surround), "a 5.1 voice starts"));
            const std::span<const float> out = rig.Render(Block);
            const float fold = 0.70710678F;
            Check(Near(out[0], 0.1F + fold * (0.4F + 0.04F), 1e-5F), "a 5.1 source folds front, centre and surround to the left");
            Check(Near(out[1], 0.2F + fold * (0.4F + 0.08F), 1e-5F), "a 5.1 source folds front, centre and surround to the right");
        }
        {
            MixerRig rig(Rate);
            MemoryMixerSource silent(2, Rate, Constant(100, 2, 0.5F));
            MixerVoiceStart bad = StartOf(silent);
            bad.startFrame = 100;
            Check(std::holds_alternative<std::string>(rig.mixer.StartVoice(bad)), "a start frame at the source's end is refused");
            bad = MixerVoiceStart{};
            Check(std::holds_alternative<std::string>(rig.mixer.StartVoice(bad)), "a start without a source is refused");
        }
    }

    void TestBuses()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Constant(100000, 2, 0.8F));
        const MixerBusId outer = MustCreateBus(rig.mixer, MixerBusId{}, "a bus is created under the master");
        const MixerBusId inner = MustCreateBus(rig.mixer, outer, "a bus is created under a bus");
        Check(!rig.mixer.SetBusVolume(outer, 0.5F).has_value() && !rig.mixer.SetBusVolume(inner, 0.5F).has_value(), "bus volumes are accepted");
        static_cast<void>(rig.Render(Block));
        MixerVoiceStart onOuter = StartOf(source);
        onOuter.bus = outer;
        const MixerVoiceId outerVoice = MustStart(rig.mixer, onOuter, "a voice starts in a bus");
        Check(IsLevel(rig.Render(Block), 0, Block, 0.4F), "a bus's volume multiplies its voices");
        rig.mixer.StopVoice(outerVoice);
        static_cast<void>(rig.Render(Block));
        MixerVoiceStart onInner = StartOf(source);
        onInner.bus = inner;
        static_cast<void>(MustStart(rig.mixer, onInner, "a voice starts in a nested bus"));
        Check(IsLevel(rig.Render(Block), 0, Block, 0.2F), "a nested bus plays through its parent's volume too");

        Check(!rig.mixer.SetBusVolume(MixerBusId{}, 0.5F).has_value(), "the master volume is accepted");
        const std::span<const float> masterRamp = rig.Render(Block);
        Check(Near(masterRamp[0], 0.2F * (1.0F - 0.5F / MixerRampFrames), 1e-5F) && IsLevel(masterRamp, MixerRampFrames, Block, 0.1F),
              "the master bus's volume ramps and multiplies everything");
        Check(!rig.mixer.SetBusVolume(MixerBusId{}, 1.0F).has_value(), "the master volume is accepted");
        static_cast<void>(rig.Render(Block));

        Check(!rig.mixer.SetBusMuted(outer, true).has_value(), "a mute is accepted");
        const std::span<const float> muted = rig.Render(Block);
        Check(muted[0] > 0.0F && IsSilent(muted, MixerRampFrames, Block), "a muted bus fades out with everything under it");
        Check(!rig.mixer.SetBusMuted(outer, false).has_value(), "an unmute is accepted");
        Check(IsLevel(rig.Render(Block), MixerRampFrames, Block, 0.2F), "an unmuted bus comes back to its volume");

        // Destroying a bus: what was under it goes on under the master.
        rig.mixer.DestroyBus(outer);
        Check(!rig.mixer.IsBusLive(outer) && rig.mixer.IsBusLive(inner), "a destroyed bus is gone and its child bus stays");
        Check(IsLevel(rig.Render(Block), 0, Block, 0.4F), "a destroyed bus's child bus plays under the master");
        Check(rig.mixer.SetBusVolume(outer, 1.0F).has_value(), "changing a destroyed bus gives a reason");
        MixerVoiceStart onGone = StartOf(source);
        onGone.bus = outer;
        Check(std::holds_alternative<std::string>(rig.mixer.StartVoice(onGone)), "a voice cannot start in a destroyed bus");
    }

    void TestBusPitch()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Sine(48000, 2, 1000.0, Rate));
        const MixerBusId outer = MustCreateBus(rig.mixer, MixerBusId{}, "a bus is created");
        const MixerBusId inner = MustCreateBus(rig.mixer, outer, "a nested bus is created");
        Check(!rig.mixer.SetBusPitch(outer, 2.0F).has_value(), "a bus pitch is accepted");
        MixerVoiceStart start = StartOf(source);
        start.bus = inner;
        static_cast<void>(MustStart(rig.mixer, start, "a voice starts in the nested bus"));
        const std::vector<float> out = rig.RenderMany(Block, 8);
        const double error = WorstError(out, EdgeFrames, Block * 8, [](const std::size_t frame) {
            return std::sin(2.0 * std::numbers::pi * 2000.0 * static_cast<double>(frame) / Rate);
        });
        Check(error < 1e-3, "a bus's pitch multiplies the pitch of the voices in the buses under it");
    }

    void TestBusLimit()
    {
        MixerRig rig(Rate, AudioMixerLimits{.buses = 2});
        const MixerBusId first = MustCreateBus(rig.mixer, MixerBusId{}, "the first bus is created");
        static_cast<void>(MustCreateBus(rig.mixer, MixerBusId{}, "the second bus is created"));
        Check(std::holds_alternative<std::string>(rig.mixer.CreateBus(MixerBusId{})), "a bus past the limit is refused with a reason");
        rig.mixer.DestroyBus(first);
        static_cast<void>(rig.Render(Block));
        const MixerBusId again = MustCreateBus(rig.mixer, MixerBusId{}, "a destroyed bus's slot is used again");
        Check(!rig.mixer.IsBusLive(first) && rig.mixer.IsBusLive(again), "the old bus id names nothing once its slot is used again");
        rig.mixer.DestroyBus(MixerBusId{});
        Check(rig.mixer.IsBusLive(MixerBusId{}), "the master bus cannot be destroyed");
    }

    void TestFadePoints()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Constant(100000, 2, 0.5F));
        const MixerBusId bus = MustCreateBus(rig.mixer, MixerBusId{}, "a bus is created");
        MixerVoiceStart start = StartOf(source);
        start.bus = bus;
        static_cast<void>(MustStart(rig.mixer, start, "a voice starts in the bus"));
        Check(!rig.mixer.AddBusFadePoint(bus, 256, 1.0F, false).has_value() && !rig.mixer.AddBusFadePoint(bus, 512, 0.0F, false).has_value(),
              "fade points are accepted");
        const std::vector<float> out = rig.RenderMany(Block, 3);
        Check(IsLevel(out, 0, 256, 0.5F), "the envelope is 1 before its first point");
        bool line = true;
        for (std::size_t frame = 256; frame < 512; ++frame)
            line = line && Near(out[frame * 2], 0.5F * (1.0F - static_cast<float>(frame - 256) / 256.0F), 1e-5F);
        Check(line, "the envelope is a straight line between two points");
        Check(IsSilent(out, 512, Block * 3), "the envelope holds its last point's volume");

        // A point with a ramp arrives over MixerRampFrames.
        Check(!rig.mixer.AddBusFadePoint(bus, 1024, 1.0F, true).has_value(), "a ramped fade point is accepted");
        const std::vector<float> ramped = rig.RenderMany(Block, 2);
        // ramped starts at clock 768.
        Check(IsSilent(ramped, 0, 1024 - MixerRampFrames - 768), "the envelope stays where it was until the ramp begins");
        Check(Near(ramped[(1024 - 768 - MixerRampFrames / 2) * 2], 0.25F, 1e-5F), "a ramped point is reached in a straight line over MixerRampFrames");
        Check(IsLevel(ramped, 1024 - 768, Block * 2, 0.5F), "a ramped point's volume holds from its clock on");

        Check(!rig.mixer.AddBusFadePoint(bus, 2000, 0.0F, false).has_value(), "a later fade point is accepted");
        Check(!rig.mixer.ClearBusFadePoints(bus, 1500, 3000).has_value(), "clearing fade points is accepted");
        Check(IsLevel(rig.RenderMany(Block, 4), 0, Block * 4, 0.5F), "a cleared fade point no longer shapes the envelope");

        MixerRig small(Rate, AudioMixerLimits{.fadePoints = 2});
        const MixerBusId limited = MustCreateBus(small.mixer, MixerBusId{}, "a bus is created");
        Check(!small.mixer.AddBusFadePoint(limited, 100000, 1.0F, false).has_value() && !small.mixer.AddBusFadePoint(limited, 200000, 1.0F, false).has_value(),
              "fade points up to the limit are accepted");
        Check(small.mixer.AddBusFadePoint(limited, 300000, 1.0F, false).has_value(), "a fade point past the limit is refused with a reason");
    }

    void TestVoiceLimit()
    {
        MixerRig rig(Rate, AudioMixerLimits{.voices = 4});
        MemoryMixerSource source(2, Rate, Constant(100000, 2, 0.1F));
        std::vector<MixerVoiceId> voices;
        for (int index = 0; index < 4; ++index)
            voices.push_back(MustStart(rig.mixer, StartOf(source), "a voice inside the limit starts"));
        const auto refused = rig.mixer.StartVoice(StartOf(source));
        Check(std::holds_alternative<std::string>(refused), "a voice past the limit is refused with a reason");
        Check(IsLevel(rig.Render(Block), 0, Block, 0.4F, 1e-5F), "the voices that play are not cut for a new one");
        rig.mixer.StopVoice(voices[0]);
        static_cast<void>(rig.Render(Block));
        static_cast<void>(MustStart(rig.mixer, StartOf(source), "a voice starts once another has ended"));
        Check(rig.mixer.LiveVoices() == 4, "the mixer counts its live voices");
    }

    void TestCommandQueueFull()
    {
        MixerRig rig(Rate, AudioMixerLimits{.commands = 8});
        MemoryMixerSource source(2, Rate, Constant(100000, 2, 0.5F));
        const MixerVoiceId voice = MustStart(rig.mixer, StartOf(source), "a voice starts");
        int accepted = 0;
        std::optional<std::string> reason;
        for (int index = 0; index < 20 && !reason; ++index)
        {
            reason = rig.mixer.SetVoiceVolume(voice, 1.0F);
            accepted += reason ? 0 : 1;
        }
        Check(accepted == 7 && reason.has_value(), "a change that does not fit in the command queue is refused with a reason");
        Check(std::holds_alternative<std::string>(rig.mixer.StartVoice(StartOf(source))), "a start that does not fit in the command queue is refused");
        Check(rig.mixer.LiveVoices() == 1, "a refused start leaves no voice behind");
        // A stop is never refused: it is sent once the queue has room.
        rig.mixer.StopVoice(voice);
        static_cast<void>(rig.Render(Block));
        rig.mixer.Collect();
        Check(rig.mixer.IsVoiceLive(voice), "a stop that waited for room has not reached the mixer before Collect sends it");
        static_cast<void>(rig.Render(Block));
        rig.mixer.Collect();
        Check(!rig.mixer.IsVoiceLive(voice), "a stop sent with a full queue still ends the voice");
        Check(!rig.mixer.SetBusVolume(MixerBusId{}, 1.0F).has_value(), "the queue takes changes again once a block has taken them");
    }

    void TestSkippedFrames()
    {
        MixerRig rig(Rate);
        MemoryMixerSource music(2, Rate, IndexSignal(20000));
        static_cast<void>(MustStart(rig.mixer, StartOf(music), "a voice starts"));
        static_cast<void>(rig.Render(Block));
        // A second voice scheduled inside the gap to come, a third that starts at once, a fourth that is paused.
        MemoryMixerSource scheduled(2, Rate, IndexSignal(20000));
        MemoryMixerSource immediate(2, Rate, IndexSignal(20000));
        MemoryMixerSource held(2, Rate, IndexSignal(20000));
        MixerRig late(Rate), now(Rate), paused(Rate);
        for (MixerRig* const other : {&late, &now, &paused})
            static_cast<void>(other->Render(Block));
        MixerVoiceStart inGap = StartOf(scheduled);
        inGap.startClock = Block + 400;
        static_cast<void>(MustStart(late.mixer, inGap, "a scheduled voice starts"));
        MixerVoiceStart atOnce = StartOf(immediate);
        atOnce.startFrame = 7;
        static_cast<void>(MustStart(now.mixer, atOnce, "a voice starts at once"));
        MixerVoiceStart heldStart = StartOf(held);
        heldStart.paused = true;
        const MixerVoiceId heldVoice = MustStart(paused.mixer, heldStart, "a paused voice starts");

        constexpr std::uint64_t Gap = 1000;
        const std::span<const float> out = rig.Render(Block * 2, Gap);
        Check(rig.mixer.Clock() == Block + Gap + Block * 2, "skipped frames move the clock on");
        bool fadedIn = true;
        for (std::uint32_t frame = 0; frame < MixerSkipFadeFrames; ++frame)
        {
            const float gain = static_cast<float>(frame) / MixerSkipFadeFrames;
            const float expected = static_cast<float>(Block + Gap + frame + 1) * IndexScale * gain;
            fadedIn = fadedIn && Near(out[frame * 2], expected);
        }
        Check(fadedIn, "after skipped frames a voice is where its clock says, and the mix fades in over MixerSkipFadeFrames");
        Check(IsIndexRun(out, MixerSkipFadeFrames, Block * 2, Block + Gap + MixerSkipFadeFrames), "after the fade the mix is at full level");
        const AudioMixerCounters counters = rig.mixer.Counters();
        Check(counters.skips == 1 && counters.skippedFrames == Gap, "the mixer counts skips and skipped frames");

        const std::span<const float> lateOut = late.Render(Block * 2, Gap);
        Check(IsIndexRun(lateOut, MixerSkipFadeFrames, Block * 2, Gap - 400 + MixerSkipFadeFrames),
              "a voice whose start clock lies in the skipped frames starts as far in as its clock says");
        const std::span<const float> nowOut = now.Render(Block * 2, Gap);
        Check(IsIndexRun(nowOut, MixerSkipFadeFrames, Block * 2, 7 + MixerSkipFadeFrames), "a voice that starts at once starts after the skipped frames, from its start frame");
        static_cast<void>(paused.Render(Block * 2, Gap));
        Check(!paused.mixer.SetVoicePaused(heldVoice, false).has_value(), "a resume is accepted");
        static_cast<void>(paused.Render(Block * 2));
        Check(IsIndexRun(paused.Render(Block), 0, Block, Block * 2), "a paused voice does not move with skipped frames");

        // The process stood still while a sounding voice was paused, and the resume comes with the block that brings
        // the skipped frames: without a clock the voice goes on from the place the pause found, and with a start
        // clock it is where that clock says.
        for (const bool withClock : {false, true})
        {
            MixerRig woken(Rate);
            MemoryMixerSource song(2, Rate, IndexSignal(20000));
            const MixerVoiceId voice = MustStart(woken.mixer, StartOf(song), "a voice starts");
            static_cast<void>(woken.Render(Block));
            Check(!woken.mixer.SetVoicePaused(voice, true).has_value(), "a pause is accepted");
            static_cast<void>(woken.RenderMany(Block, 2));
            // The clock is 3 blocks; the place the pause found is 1 block.
            constexpr std::uint64_t ClockInGap = Block * 3 + 300;
            if (withClock)
                Check(!woken.mixer.SetVoiceDelay(voice, ClockInGap, std::nullopt).has_value(), "a start clock is accepted");
            Check(!woken.mixer.SetVoicePaused(voice, false).has_value(), "a resume is accepted");
            const std::span<const float> wokenOut = woken.Render(Block * 2, Gap);
            const std::size_t expected = Block + (withClock ? Gap - 300 : 0) + MixerSkipFadeFrames;
            Check(woken.mixer.Clock() == Block * 3 + Gap + Block * 2, "the clock moves on by the skipped frames");
            Check(IsIndexRun(wokenOut, MixerSkipFadeFrames, Block * 2, expected),
                  withClock ? "a voice resumed with a start clock in the skipped frames is as far in as the clock says"
                            : "a voice resumed without a clock in the block of the skipped frames keeps the place the pause found");
        }
        // A voice paused by the block that brings the skipped frames stays where the pause found it.
        {
            MixerRig stopped(Rate);
            MemoryMixerSource song(2, Rate, IndexSignal(20000));
            const MixerVoiceId voice = MustStart(stopped.mixer, StartOf(song), "a voice starts");
            static_cast<void>(stopped.Render(Block));
            Check(!stopped.mixer.SetVoicePaused(voice, true).has_value(), "a pause is accepted");
            static_cast<void>(stopped.Render(Block, Gap));
            Check(!stopped.mixer.SetVoicePaused(voice, false).has_value(), "a resume is accepted");
            const std::span<const float> stoppedOut = stopped.Render(Block);
            Check(IsIndexRun(stoppedOut, MixerRampFrames, Block, Block + MixerRampFrames),
                  "a voice paused in the block of the skipped frames does not move with them");
        }

        // A gap past a voice's end clock or its source's end ends it.
        MixerRig ending(Rate);
        MemoryMixerSource shortSource(2, Rate, IndexSignal(600));
        const MixerVoiceId shortVoice = MustStart(ending.mixer, StartOf(shortSource), "a short voice starts");
        static_cast<void>(ending.Render(Block));
        const std::span<const float> after = ending.Render(Block, Gap);
        ending.mixer.Collect();
        Check(IsSilent(after, 0, Block) && !ending.mixer.IsVoiceLive(shortVoice), "a voice whose source ends in the skipped frames has ended");
    }

    void TestMissingSourceFrames()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, IndexSignal(4000));
        source.SetLoadedFrames(100);
        static_cast<void>(MustStart(rig.mixer, StartOf(source), "a voice starts"));
        const std::vector<float> out = rig.RenderMany(Block, 2);
        Check(IsIndexRun(out, 0, 100, 0) && IsSilent(out, 100, Block * 2), "frames a source does not have yet play as silence");
        source.SetLoadedFrames(4000);
        Check(IsIndexRun(rig.Render(Block), 0, Block, Block * 2), "a voice goes on in time while its source's frames are missing");
        Check(rig.mixer.Counters().missingSourceFrames == Block * 2 - 100, "the mixer counts the frames a source did not have");
    }

    void TestConfigure()
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Constant(100000, 2, 0.5F));
        const MixerBusId bus = MustCreateBus(rig.mixer, MixerBusId{}, "a bus is created");
        Check(!rig.mixer.SetBusVolume(bus, 0.5F).has_value(), "a bus volume is accepted");
        MixerVoiceStart start = StartOf(source);
        start.bus = bus;
        const MixerVoiceId voice = MustStart(rig.mixer, start, "a voice starts");
        static_cast<void>(rig.Render(Block));
        rig.mixer.Configure(44100);
        Check(rig.mixer.SampleRate() == 44100 && rig.mixer.Clock() == 0, "Configure sets the rate and starts the clock again");
        Check(!rig.mixer.IsVoiceLive(voice) && rig.mixer.LiveVoices() == 0, "Configure ends every voice");
        Check(IsSilent(rig.Render(Block), 0, Block), "nothing plays after Configure");
        Check(rig.mixer.IsBusLive(bus), "Configure keeps the buses");
        MemoryMixerSource other(2, 44100, Constant(1000, 2, 0.5F));
        MixerVoiceStart again = StartOf(other);
        again.bus = bus;
        static_cast<void>(MustStart(rig.mixer, again, "a voice starts after Configure"));
        Check(IsLevel(rig.Render(Block), 0, Block, 0.25F), "a bus keeps its volume over Configure");

        AudioMixer unconfigured{AudioMixerLimits{}};
        Check(std::holds_alternative<std::string>(unconfigured.StartVoice(StartOf(source))), "a mixer without a rate refuses voices");
    }

    // A small generator of the same numbers every run.
    class Sequence
    {
    public:
        explicit Sequence(const std::uint32_t seed) : state_(seed) {}
        [[nodiscard]] std::uint32_t Next() noexcept
        {
            state_ = state_ * 1664525U + 1013904223U;
            return state_ >> 8;
        }
        [[nodiscard]] std::uint32_t Below(const std::uint32_t bound) noexcept { return Next() % bound; }

    private:
        std::uint32_t state_;
    };

    // Rendering asks nothing of the heap, whatever the block has to do.
    void TestRenderUsesNoHeap()
    {
        MixerRig rig(Rate);
        MemoryMixerSource stereo(2, Rate, IndexSignal(30000));
        MemoryMixerSource mono(1, 44100, Sine(30000, 1, 440.0, 44100.0));
        MemoryMixerSource surround(6, 96000, Constant(30000, 6, 0.01F));
        IMixerSource* const sources[] = {&stereo, &mono, &surround};
        Sequence random(7);
        std::vector<MixerVoiceId> voices;
        std::vector<MixerBusId> buses{MixerBusId{}};
        for (int block = 0; block < 200; ++block)
        {
            for (int change = 0; change < 6; ++change)
            {
                const std::uint32_t kind = random.Below(12);
                const MixerBusId bus = buses[random.Below(static_cast<std::uint32_t>(buses.size()))];
                if (kind < 4)
                {
                    MixerVoiceStart start = StartOf(*sources[random.Below(3)]);
                    start.bus = rig.mixer.IsBusLive(bus) ? bus : MixerBusId{};
                    start.pitch = 0.5F + static_cast<float>(random.Below(200)) / 100.0F;
                    start.startFrame = random.Below(20000);
                    if (random.Below(3) == 0)
                        start.startClock = rig.mixer.Clock() + random.Below(2000);
                    if (auto started = rig.mixer.StartVoice(start); std::holds_alternative<MixerVoiceId>(started))
                        voices.push_back(std::get<MixerVoiceId>(started));
                }
                else if (kind < 9 && !voices.empty())
                {
                    const MixerVoiceId voice = voices[random.Below(static_cast<std::uint32_t>(voices.size()))];
                    static_cast<void>(rig.mixer.SetVoiceVolume(voice, static_cast<float>(random.Below(100)) / 100.0F));
                    static_cast<void>(rig.mixer.SetVoicePaused(voice, random.Below(2) == 0));
                    static_cast<void>(rig.mixer.SetVoicePitch(voice, 0.25F + static_cast<float>(random.Below(300)) / 100.0F));
                    if (random.Below(4) == 0)
                        rig.mixer.StopVoice(voice);
                }
                else if (kind == 9 && buses.size() < 40)
                {
                    if (auto created = rig.mixer.CreateBus(rig.mixer.IsBusLive(bus) ? bus : MixerBusId{}); std::holds_alternative<MixerBusId>(created))
                        buses.push_back(std::get<MixerBusId>(created));
                }
                else if (kind == 10 && buses.size() > 1)
                {
                    rig.mixer.DestroyBus(buses.back());
                    buses.pop_back();
                }
                else if (rig.mixer.IsBusLive(bus))
                {
                    static_cast<void>(rig.mixer.SetBusVolume(bus, static_cast<float>(random.Below(100)) / 100.0F));
                    static_cast<void>(rig.mixer.SetBusPitch(bus, 0.5F + static_cast<float>(random.Below(100)) / 100.0F));
                    static_cast<void>(rig.mixer.SetBusMuted(bus, random.Below(5) == 0));
                    static_cast<void>(rig.mixer.AddBusFadePoint(bus, rig.mixer.Clock() + random.Below(3000), 0.5F, random.Below(2) == 0));
                    if (random.Below(4) == 0)
                        static_cast<void>(rig.mixer.ClearBusFadePoints(bus, 0, rig.mixer.Clock() + 1000));
                }
            }
            const std::span<const float> out = rig.Render(64 + random.Below(1000), random.Below(20) == 0 ? random.Below(5000) : 0);
            bool finite = true;
            for (const float sample : out)
                finite = finite && std::isfinite(sample);
            if (!finite)
            {
                Check(false, "the mix stays finite");
                break;
            }
            rig.mixer.Collect();
            std::erase_if(voices, [&rig](const MixerVoiceId voice) { return !rig.mixer.IsVoiceLive(voice); });
        }
        Check(rig.heapUses == 0, "rendering asks nothing of the heap (" + std::to_string(rig.heapUses) + " uses)");
    }

    // What the watchdog thread of TestRenderWhileClientFrozen writes when rendering does not come back: the heap may be
    // locked by the frozen thread then, so it writes without it and ends the process.
    void FailFrozen() noexcept
    {
        constexpr std::string_view message = "FAILED: rendering waited for the frozen Client thread\n";
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), message.data(), static_cast<DWORD>(message.size()), &written, nullptr);
        TerminateProcess(GetCurrentProcess(), 1);
    }

    // Rendering never waits for the Client thread: it goes on while that thread is frozen at any point of its calls,
    // which it could not do if the two shared a lock (the heap's included).
    void TestRenderWhileClientFrozen()
    {
        AudioMixer mixer{AudioMixerLimits{.voices = 16, .commands = 256}};
        mixer.Configure(Rate);
        MemoryMixerSource stereo(2, Rate, IndexSignal(30000));
        MemoryMixerSource mono(1, 44100, Sine(30000, 1, 440.0, 44100.0));
        const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        Check(done != nullptr, "the watchdog's event is created");
        if (done == nullptr)
            return;
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> clientCalls{0};
        std::thread client([&] {
            Sequence random(11);
            // A voice and the source it reads, which a restart must name.
            struct Held
            {
                MixerVoiceId voice;
                IMixerSource* source{};
            };
            std::vector<Held> voices;
            std::vector<MixerBusId> buses{MixerBusId{}};
            while (!stop.load(std::memory_order_relaxed))
            {
                MixerVoiceStart start = StartOf(random.Below(2) == 0 ? static_cast<IMixerSource&>(stereo) : mono);
                start.bus = buses[random.Below(static_cast<std::uint32_t>(buses.size()))];
                if (auto started = mixer.StartVoice(start); std::holds_alternative<MixerVoiceId>(started))
                    voices.push_back({std::get<MixerVoiceId>(started), start.source});
                if (!voices.empty())
                {
                    Held& held = voices[random.Below(static_cast<std::uint32_t>(voices.size()))];
                    static_cast<void>(mixer.SetVoiceVolume(held.voice, 0.5F));
                    MixerVoiceStart again = start;
                    again.source = held.source;
                    if (auto restarted = mixer.RestartVoice(held.voice, again); std::holds_alternative<MixerVoiceId>(restarted))
                        held.voice = std::get<MixerVoiceId>(restarted);
                    if (random.Below(2) == 0)
                        mixer.StopVoice(held.voice);
                }
                if (random.Below(50) == 0 && buses.size() < 8)
                {
                    if (auto created = mixer.CreateBus(MixerBusId{}); std::holds_alternative<MixerBusId>(created))
                        buses.push_back(std::get<MixerBusId>(created));
                }
                if (random.Below(80) == 0 && buses.size() > 1)
                {
                    mixer.DestroyBus(buses.back());
                    buses.pop_back();
                }
                mixer.Collect();
                std::erase_if(voices, [&mixer](const Held& held) { return !mixer.IsVoiceLive(held.voice); });
                clientCalls.fetch_add(1, std::memory_order_relaxed);
            }
        });

        std::thread watchdog([done] {
            constexpr DWORD LongestMilliseconds = 60000;
            if (WaitForSingleObject(done, LongestMilliseconds) != WAIT_OBJECT_0)
                FailFrozen();
        });

        std::vector<float> samples(static_cast<std::size_t>(Block) * AudioOutputChannels);
        AudioOutputBlock block;
        block.samples = samples;
        block.frames = Block;
        const HANDLE clientThread = client.native_handle();
        std::size_t heapUses = 0;
        constexpr int Freezes = 1500;
        for (int freeze = 0; freeze < Freezes; ++freeze)
        {
            // Let the Client thread get through a few of its calls, then stop it wherever it is.
            const std::uint64_t until = clientCalls.load(std::memory_order_relaxed) + static_cast<std::uint64_t>(freeze % 3);
            while (clientCalls.load(std::memory_order_relaxed) < until)
                std::this_thread::yield();
            for (volatile int spin = 0; spin < (freeze % 97) * 20; spin = spin + 1)
            {
            }
            SuspendThread(clientThread);
            // SuspendThread only asks; reading the context waits until the thread really stands still.
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            GetThreadContext(clientThread, &context);
            {
                const AllocationWatch watch;
                for (int render = 0; render < 2; ++render)
                    mixer.Render(block);
                heapUses += watch.Count();
            }
            ResumeThread(clientThread);
        }
        stop.store(true, std::memory_order_relaxed);
        client.join();
        SetEvent(done);
        watchdog.join();
        CloseHandle(done);
        Check(heapUses == 0, "rendering beside a busy Client thread asks nothing of the heap");
        Check(clientCalls.load() > Freezes / 2, "the Client thread ran between the freezes");
    }

    [[nodiscard]] double MicrosecondsSince(const std::chrono::steady_clock::time_point begin)
    {
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count();
    }

    struct BlockTimes
    {
        double average{}, worst{};
    };

    // How long one block of `frames` frames takes with what the rig has playing, in microseconds.
    [[nodiscard]] BlockTimes TimeBlocks(MixerRig& rig, const std::uint32_t frames, const int blocks)
    {
        BlockTimes times;
        for (int block = 0; block < blocks; ++block)
        {
            const auto begin = std::chrono::steady_clock::now();
            static_cast<void>(rig.Render(frames));
            const double taken = MicrosecondsSince(begin);
            times.average += taken / blocks;
            times.worst = std::max(times.worst, taken);
        }
        return times;
    }

    constexpr std::uint32_t DeviceBlock = 480;
    // Blocks one load is timed over: few, since a debug build mixes the widest kernel far slower than real time.
    constexpr int TimedBlocks = 30;

    // Every voice in use: the 257th start is refused and the 256 go on; a block of them is timed.
    void StressFullVoices()
    {
        const AudioMixerLimits limits;
        MixerRig idle(Rate);
        const BlockTimes idleTimes = TimeBlocks(idle, DeviceBlock, 200);

        struct Load
        {
            std::uint32_t sourceRate{};
            float pitch{};
        };
        // Copied frame by frame, read between frames with the narrow kernel, and with the widest kernel.
        for (const Load load : {Load{48000U, 1.0F}, Load{44100U, 1.0F}, Load{48000U, 4.0F}})
        {
            const std::uint32_t sourceRate = load.sourceRate;
            MixerRig rig(Rate);
            MemoryMixerSource source(2, sourceRate, Sine(960000, 2, 440.0, sourceRate));
            std::vector<MixerVoiceId> voices;
            for (std::uint32_t index = 0; index < limits.voices; ++index)
            {
                MixerVoiceStart start = StartOf(source);
                start.pitch = load.pitch;
                start.volume = 1.0F / static_cast<float>(limits.voices);
                start.startFrame = index * 16;
                voices.push_back(MustStart(rig.mixer, start, "every voice inside the limit starts"));
                // The queue holds fewer commands than a client may send in one go: a block takes them in between.
                if (index % 64 == 63)
                    static_cast<void>(rig.Render(DeviceBlock));
            }
            Check(rig.mixer.LiveVoices() == limits.voices, "256 voices are live at once");
            Check(std::holds_alternative<std::string>(rig.mixer.StartVoice(StartOf(source))), "the 257th voice is refused");
            const BlockTimes times = TimeBlocks(rig, DeviceBlock, TimedBlocks);
            rig.mixer.Collect();
            Check(rig.mixer.LiveVoices() == limits.voices, "a refused start cuts none of the 256 voices");
            Check(rig.heapUses == 0, "256 voices are mixed without the heap");
            std::cout << "mixer stress: 256 voices of " << sourceRate << " Hz at pitch " << load.pitch
                      << ", a 480-frame block (10000 us of sound) takes " << times.average << " us on average, " << times.worst
                      << " us at worst (idle " << idleTimes.average << " us)\n";
            // All stop at once and every slot comes back.
            for (std::size_t index = 0; index < voices.size(); ++index)
            {
                rig.mixer.StopVoice(voices[index]);
                if (index % 64 == 63)
                    static_cast<void>(rig.Render(DeviceBlock));
            }
            static_cast<void>(rig.Render(DeviceBlock));
            static_cast<void>(rig.Render(DeviceBlock));
            rig.mixer.Collect();
            Check(rig.mixer.LiveVoices() == 0, "256 stopped voices all end");
            int restarted = 0;
            for (std::uint32_t index = 0; index < limits.voices; ++index)
            {
                restarted += std::holds_alternative<MixerVoiceId>(rig.mixer.StartVoice(StartOf(source))) ? 1 : 0;
                if (index % 64 == 63)
                    static_cast<void>(rig.Render(DeviceBlock));
            }
            Check(restarted == static_cast<int>(limits.voices), "every slot is used again after 256 voices ended");
        }
    }

    // More changes than the queue holds between two blocks: the extra ones are refused with a reason, stops still
    // arrive, and nothing is left hanging.
    void StressFullCommandQueue()
    {
        const AudioMixerLimits limits;
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Constant(480000, 2, 0.001F));
        std::vector<MixerVoiceId> voices;
        for (int index = 0; index < 32; ++index)
            voices.push_back(MustStart(rig.mixer, StartOf(source), "a voice starts"));
        static_cast<void>(rig.Render(DeviceBlock));
        int refused = 0, accepted = 0;
        for (int round = 0; round < 50; ++round)
        {
            for (std::uint32_t change = 0; change < limits.commands * 2; ++change)
            {
                const bool wasRefused = rig.mixer.SetVoiceVolume(voices[change % voices.size()], 1.0F).has_value();
                refused += wasRefused ? 1 : 0;
                accepted += wasRefused ? 0 : 1;
            }
            // With the queue full, every voice is stopped and started again.
            for (MixerVoiceId& voice : voices)
                rig.mixer.StopVoice(voice);
            static_cast<void>(rig.Render(DeviceBlock));
            rig.mixer.Collect();
            static_cast<void>(rig.Render(DeviceBlock));
            rig.mixer.Collect();
            Check(rig.mixer.LiveVoices() == 0, "stops sent with a full queue end their voices");
            for (MixerVoiceId& voice : voices)
                voice = MustStart(rig.mixer, StartOf(source), "a voice starts again after the queue was full");
            static_cast<void>(rig.Render(DeviceBlock));
        }
        Check(accepted == static_cast<int>(limits.commands) * 50 && refused == static_cast<int>(limits.commands) * 50,
              "the queue takes as many changes as it holds between two blocks and refuses the rest");
        Check(rig.heapUses == 0, "a full command queue is taken without the heap");
    }

    // One sound started again every block, as a held key would: each start stops the one before, and voices never run
    // out. Then one voice restarted in place as fast as blocks come.
    void StressRapidRestart()
    {
        MixerRig rig(Rate);
        MemoryMixerSource hit(2, 44100, Sine(22050, 2, 880.0, 44100.0));
        std::optional<MixerVoiceId> sounding;
        std::size_t mostLive = 0;
        int refused = 0;
        constexpr std::uint32_t SmallBlock = 64;
        for (int block = 0; block < 20000; ++block)
        {
            if (sounding)
                rig.mixer.StopVoice(*sounding);
            const auto started = rig.mixer.StartVoice(StartOf(hit));
            refused += std::holds_alternative<std::string>(started) ? 1 : 0;
            sounding = std::holds_alternative<MixerVoiceId>(started) ? std::optional(std::get<MixerVoiceId>(started)) : std::nullopt;
            static_cast<void>(rig.Render(SmallBlock));
            rig.mixer.Collect();
            mostLive = std::max(mostLive, rig.mixer.LiveVoices());
        }
        Check(refused == 0, "a sound started again every block is never refused");
        Check(mostLive <= 3, "a sound started again every block keeps at most the fading voices alive (" + std::to_string(mostLive) + ")");

        MemoryMixerSource music(2, Rate, IndexSignal(60000));
        MixerVoiceId voice = MustStart(rig.mixer, StartOf(music), "a voice starts");
        bool exact = true;
        Sequence random(3);
        if (sounding)
            rig.mixer.StopVoice(*sounding);
        static_cast<void>(rig.RenderMany(SmallBlock, 4));
        for (int block = 0; block < 20000 && exact; ++block)
        {
            MixerVoiceStart again = StartOf(music);
            again.startFrame = random.Below(50000);
            const auto restarted = rig.mixer.RestartVoice(voice, again);
            exact = std::holds_alternative<MixerVoiceId>(restarted);
            voice = exact ? std::get<MixerVoiceId>(restarted) : voice;
            exact = exact && IsIndexRun(rig.Render(SmallBlock), 0, SmallBlock, static_cast<std::size_t>(again.startFrame));
        }
        Check(exact, "a voice restarted every block plays from each new place at once");
        rig.mixer.Collect();
        Check(rig.mixer.LiveVoices() == 1, "restarting a voice leaves that one voice (" + std::to_string(rig.mixer.LiveVoices()) + ")");
        Check(rig.heapUses == 0, "restarting uses no heap (" + std::to_string(rig.heapUses) + " uses)");
    }
}

int TestAudioMixer()
{
    failureCount = 0;
    TestPlainPlayback();
    TestStartAndEndClocks();
    TestVoiceDelay();
    TestVolumeRamp();
    TestPauseAndResume();
    TestStopAndReuse();
    TestRestart();
    TestRestartAroundTheEnd();
    TestPitchAndResampling();
    TestChannelLayouts();
    TestBuses();
    TestBusPitch();
    TestBusLimit();
    TestFadePoints();
    TestVoiceLimit();
    TestCommandQueueFull();
    TestSkippedFrames();
    TestMissingSourceFrames();
    TestConfigure();
    TestRenderUsesNoHeap();
    TestRenderWhileClientFrozen();
    return failureCount;
}

int TestAudioMixerStress()
{
    failureCount = 0;
    StressFullVoices();
    StressFullCommandQueue();
    StressRapidRestart();
    return failureCount;
}
