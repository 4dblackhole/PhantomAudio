// The effects of a bus, through the mixer: what each does to a sound, how they come and go, and what a program can do
// to them in any order.
#include "Mixer/AudioMixer.h"
#include "Mixer/Effects/MixerEffect.h"
#include "MixerTestSupport.h"
#include "TestTable.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numbers>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace PhantomAudio;

namespace
{
    constexpr int Rate = 48000;
    constexpr std::uint32_t Block = 256;
    // Where the test sounds have their impulse: after every ramp of the start.
    constexpr std::size_t ImpulseFrame = 512;
    constexpr float ImpulseLevel = 0.5F;

    [[nodiscard]] double Decibels(const double amplitude)
    {
        return 20.0 * std::log10(std::max(amplitude, 1.0e-12));
    }

    [[nodiscard]] MixerVoiceStart StartOf(IMixerSource& source, const BusId bus = {})
    {
        MixerVoiceStart start;
        start.source = &source;
        start.bus = bus;
        return start;
    }

    [[nodiscard]] BusId MustMakeBus(Checks& check, AudioMixer& mixer, const BusId parent = {})
    {
        const auto made = mixer.CreateBus(parent);
        check(std::holds_alternative<BusId>(made), "a bus is made");
        return std::holds_alternative<BusId>(made) ? std::get<BusId>(made) : BusId{};
    }

    [[nodiscard]] EffectId MustAdd(Checks& check, AudioMixer& mixer, const BusId bus, const EffectKind kind)
    {
        const auto made = mixer.AddEffect(bus, kind);
        check(std::holds_alternative<EffectId>(made), "an effect is added");
        return std::holds_alternative<EffectId>(made) ? std::get<EffectId>(made) : EffectId{};
    }

    void MustSet(Checks& check, AudioMixer& mixer, const EffectId effect, const EffectParameter parameter, const float value)
    {
        check(!mixer.SetEffectParameter(effect, parameter, value), "the parameter is taken");
    }

    [[nodiscard]] std::vector<float> Impulse(const std::size_t frames, const float left = ImpulseLevel, const float right = ImpulseLevel)
    {
        std::vector<float> samples(frames * 2);
        samples[ImpulseFrame * 2] = left;
        samples[ImpulseFrame * 2 + 1] = right;
        return samples;
    }

    [[nodiscard]] std::vector<float> Sine(const std::size_t frames, const double hertz, const float level = 0.5F)
    {
        std::vector<float> samples(frames * 2);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const double phase = 2.0 * std::numbers::pi * hertz * static_cast<double>(frame) / Rate;
            samples[frame * 2] = samples[frame * 2 + 1] = level * static_cast<float>(std::sin(phase));
        }
        return samples;
    }

    [[nodiscard]] std::size_t BlocksOf(const std::size_t frames) { return frames / Block; }

    // What one effect on the master makes of `sound`.
    [[nodiscard]] std::vector<float> Through(Checks& check, const EffectKind kind, const EffectParameter parameter,
                                             const float value, std::vector<float> sound, const int rate = Rate)
    {
        MixerRig rig(rate);
        const std::size_t frames = sound.size() / 2;
        MemoryMixerSource source(2, static_cast<std::uint32_t>(rate), std::move(sound));
        MustSet(check, rig.mixer, MustAdd(check, rig.mixer, BusId{}, kind), parameter, value);
        check(std::holds_alternative<VoiceId>(rig.mixer.StartVoice(StartOf(source))), "the sound starts");
        std::vector<float> heard = rig.RenderMany(Block, BlocksOf(frames));
        check(rig.heapUses == 0, "an effect asks nothing of the heap");
        return heard;
    }

    // How much of a frequency is left of the impulse, in dB.
    [[nodiscard]] double LevelAt(const std::vector<float>& heard, const double hertz, const int rate)
    {
        std::complex<double> sum;
        for (std::size_t frame = ImpulseFrame; frame < heard.size() / 2; ++frame)
        {
            const double turn = -2.0 * std::numbers::pi * hertz * static_cast<double>(frame - ImpulseFrame) / rate;
            sum += static_cast<double>(heard[frame * 2]) * std::polar(1.0, turn);
        }
        return Decibels(std::abs(sum) / ImpulseLevel);
    }

    [[nodiscard]] bool Near(const double value, const double expected, const double tolerance)
    {
        return std::abs(value - expected) <= tolerance;
    }

    void FiltersTakeAwayWhatTheyShould(Checks& check)
    {
        constexpr std::size_t Frames = 16384;
        for (const int rate : {44100, 48000, 96000})
        {
            for (const float cutoff : {200.0F, 1000.0F, 4000.0F})
            {
                const std::string name = " (" + std::to_string(static_cast<int>(cutoff)) + " Hz at " + std::to_string(rate) + ")";
                const std::vector<float> low =
                    Through(check, EffectKind::LowPass, EffectParameter::CutoffHz, cutoff, Impulse(Frames), rate);
                check(Near(LevelAt(low, cutoff * 0.25, rate), 0.0, 0.05), "a low-pass leaves what is below" + name);
                check(Near(LevelAt(low, cutoff, rate), -3.0, 0.1), "it is 3 dB down at the cutoff" + name);
                // The octave above a cutoff near half of the rate is squeezed: it falls by more there.
                const double above = LevelAt(low, cutoff * 2.0, rate);
                check(above <= -24.0 && above >= -29.0, "and 24 dB down an octave above" + name);

                const std::vector<float> high =
                    Through(check, EffectKind::HighPass, EffectParameter::CutoffHz, cutoff, Impulse(Frames), rate);
                check(Near(LevelAt(high, cutoff * 4.0, rate), 0.3, 0.3), "a high-pass leaves what is above" + name);
                check(Near(LevelAt(high, cutoff, rate), 0.0, 0.1), "it changes nothing at the cutoff" + name);
                check(Near(LevelAt(high, cutoff * 0.25, rate), -23.8, 0.5), "and is 24 dB down two octaves below" + name);
            }
        }
        const std::vector<float> open =
            Through(check, EffectKind::LowPass, EffectParameter::CutoffHz, 22000.0F, Impulse(Frames));
        check(Near(LevelAt(open, 12000.0, Rate), 0.0, 0.1), "an open low-pass leaves the high sounds");
        // Outside the range is the nearest end of it; above half of the rate is just under it.
        check(Through(check, EffectKind::LowPass, EffectParameter::CutoffHz, 1.0e9F, Impulse(Frames)) == open,
              "a cutoff past the range is its end");
        const std::vector<float> slow =
            Through(check, EffectKind::LowPass, EffectParameter::CutoffHz, 22000.0F, Impulse(Frames), 22050);
        check(Near(LevelAt(slow, 5000.0, 22050), 0.0, 0.1), "a cutoff the rate cannot hold is as open as it can be");
    }

    // The largest step from one frame to the next, on the left.
    [[nodiscard]] double LargestStep(const std::vector<float>& heard, const std::size_t begin, const std::size_t end)
    {
        double largest = 0.0;
        for (std::size_t frame = begin + 1; frame < end; ++frame)
            largest = std::max(largest, std::abs(static_cast<double>(heard[frame * 2]) - heard[frame * 2 - 2]));
        return largest;
    }

    void ACutoffMovesWithoutAClick(Checks& check)
    {
        constexpr double Hertz = 200.0;
        constexpr float Level = 0.5F;
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Sine(Rate * 4, Hertz, Level));
        const EffectId low = MustAdd(check, rig.mixer, BusId{}, EffectKind::LowPass);
        static_cast<void>(rig.mixer.StartVoice(StartOf(source)));
        std::vector<float> heard = rig.RenderMany(Block, 8);
        // Between the ends of what lets the sound pass, back and forth, a new one before the last arrived too.
        for (int turn = 0; turn < 200; ++turn)
        {
            MustSet(check, rig.mixer, low, EffectParameter::CutoffHz, turn % 2 == 0 ? 2000.0F : 22000.0F);
            const std::vector<float> more = rig.RenderMany(turn % 3 == 0 ? 32 : Block, 1);
            heard.insert(heard.end(), more.begin(), more.end());
        }
        const double ownStep = 2.0 * std::numbers::pi * Hertz / Rate * Level;
        check(LargestStep(heard, 0, heard.size() / 2) < ownStep * 2.0, "jumps of the cutoff do not click");
        check(std::ranges::all_of(heard, [](const float sample) { return std::abs(sample) <= Level * 1.1F; }),
              "and do not ring");
    }

    struct Room
    {
        double energyDecibels{}; // of the wet sound, against the impulse
        double seconds{};        // for 60 dB, from the fall between 5 and 35 dB
        double likeness{};       // of the two sides, -1 to 1
        std::size_t first{};     // frames from the impulse to the first echo
    };

    [[nodiscard]] Room Measure(const std::vector<float>& heard, const std::size_t side, const int rate)
    {
        Room room;
        const std::size_t frames = heard.size() / 2;
        double left = 0.0, right = 0.0, both = 0.0, all = 0.0;
        for (std::size_t frame = ImpulseFrame + 1; frame < frames; ++frame)
        {
            const double one = heard[frame * 2], other = heard[frame * 2 + 1];
            if (room.first == 0 && one != 0.0)
                room.first = frame - ImpulseFrame;
            left += one * one;
            right += other * other;
            both += one * other;
            all += static_cast<double>(heard[frame * 2 + side]) * heard[frame * 2 + side];
        }
        room.energyDecibels = 10.0 * std::log10(std::max(all, 1.0e-20) / (ImpulseLevel * ImpulseLevel));
        room.likeness = both / std::sqrt(std::max(left * right, 1.0e-20));
        // What is still to come at a frame, from the end back (Schroeder's integral).
        double still = 0.0;
        std::size_t begin = 0, end = 0;
        for (std::size_t frame = frames; frame-- > ImpulseFrame + 1;)
        {
            still += static_cast<double>(heard[frame * 2 + side]) * heard[frame * 2 + side];
            end = still < all * 10e-4 / std::sqrt(10.0) ? frame : end;
            begin = still < all / std::sqrt(10.0) ? frame : begin;
        }
        room.seconds = 2.0 * static_cast<double>(end - begin) / rate;
        return room;
    }

    // The room of a wet level of 0 dB, against the sound: within half a dB of FMOD's SFX reverb (2.3), which charts were
    // written against.
    constexpr double RoomDecibels = 2.0;

    void AReverbAddsARoom(Checks& check)
    {
        for (const int rate : {44100, 48000, 96000})
        {
            const std::string name = " at " + std::to_string(rate);
            const std::vector<float> heard = Through(check, EffectKind::Reverb, EffectParameter::WetDecibels, 0.0F,
                                                     Impulse(static_cast<std::size_t>(rate) * 3), rate);
            check(heard[ImpulseFrame * 2] == ImpulseLevel, "the sound itself is unchanged" + name);
            const Room room = Measure(heard, 0, rate);
            std::cout << "  reverb" << name << ": " << room.energyDecibels << " dB, first echo after "
                      << 1000.0 * static_cast<double>(room.first) / rate << " ms, " << room.seconds << " s, likeness "
                      << room.likeness << '\n';
            check(Near(static_cast<double>(room.first) / rate, 0.020, 0.0001), "the first echo comes after 20 ms" + name);
            check(Near(room.energyDecibels, RoomDecibels, 0.5), "the room holds a little more than the sound" + name);
            check(Near(Measure(heard, 1, rate).energyDecibels, RoomDecibels, 0.5), "on the right too" + name);
            check(room.seconds > 0.6 && room.seconds < 1.5, "the tail lasts about a second" + name);
            check(std::abs(room.likeness) < 0.2, "the sides are not alike" + name);
        }
        constexpr std::size_t Frames = Rate * 3;
        const std::vector<float> quiet =
            Through(check, EffectKind::Reverb, EffectParameter::WetDecibels, -20.0F, Impulse(Frames));
        check(Near(Measure(quiet, 0, Rate).energyDecibels, RoomDecibels - 20.0, 0.5), "20 dB less wet is 20 dB less room");
        check(Through(check, EffectKind::Reverb, EffectParameter::WetDecibels, SilentWetDecibels, Impulse(Frames)) == Impulse(Frames / Block * Block),
              "a silent reverb changes nothing at all");
        const std::vector<float> oneSide =
            Through(check, EffectKind::Reverb, EffectParameter::WetDecibels, 0.0F, Impulse(Frames, ImpulseLevel, 0.0F));
        check(Near(Measure(oneSide, 0, Rate).energyDecibels, Measure(oneSide, 1, Rate).energyDecibels, 0.5),
              "a sound on one side has its room on both");
    }

    // The frames of `heard` from `begin` on are those of `sound` from `from` on.
    [[nodiscard]] bool IsSound(const std::vector<float>& heard, const std::size_t begin, const std::span<const float> sound, const std::size_t from)
    {
        for (std::size_t sample = begin * 2; sample < heard.size(); ++sample)
        {
            if (heard[sample] != sound[from * 2 + sample - begin * 2])
                return false;
        }
        return true;
    }

    void EffectsComeAndGoWithoutAClick(Checks& check)
    {
        constexpr double Hertz = 200.0;
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Sine(Rate * 4, Hertz));
        static_cast<void>(rig.mixer.StartVoice(StartOf(source)));
        std::vector<float> heard = rig.RenderMany(Block, 4);
        const auto render = [&](const std::size_t blocks)
        {
            const std::vector<float> more = rig.RenderMany(Block, blocks);
            heard.insert(heard.end(), more.begin(), more.end());
        };
        const auto isPlain = [&](const std::size_t blocks)
        {
            const std::size_t from = heard.size() / 2 - blocks * Block;
            return IsSound(heard, from, source.Samples(), from);
        };
        const EffectId high = MustAdd(check, rig.mixer, BusId{}, EffectKind::HighPass);
        MustSet(check, rig.mixer, high, EffectParameter::CutoffHz, 4000.0F);
        render(8);
        const auto quiet = [&]
        {
            return std::all_of(heard.end() - Block * 2, heard.end(), [](const float sample) { return std::abs(sample) < 0.01F; });
        };
        check(quiet(), "a high-pass takes the low sine away");
        check(!rig.mixer.SetEffectBypassed(high, true), "it is bypassed");
        render(4);
        check(isPlain(3), "a bypassed effect leaves the sound exactly as it is");
        check(!rig.mixer.SetEffectBypassed(high, false), "and taken back");
        render(8);
        check(quiet(), "it works again");
        // Again before the ramp of the last change ended.
        for (int turn = 0; turn < 40; ++turn)
        {
            static_cast<void>(rig.mixer.SetEffectBypassed(high, turn % 2 == 0));
            const std::vector<float> more = rig.RenderMany(24, 1);
            heard.insert(heard.end(), more.begin(), more.end());
        }
        rig.mixer.RemoveEffect(high);
        check(!rig.mixer.IsEffectLive(high), "a removed effect's id is stale at once");
        check(rig.mixer.SetEffectBypassed(high, true).has_value(), "and refused");
        render(4);
        check(isPlain(3), "without the effect the sound is exactly as it is");
        const double ownStep = 2.0 * std::numbers::pi * Hertz / Rate * 0.5;
        // The whole sound comes or goes over the ramp, and the filter turns its phase meanwhile.
        const double rampStep = 0.5 / MixerRampFrames;
        check(LargestStep(heard, 0, heard.size() / 2) < ownStep + 2.0 * rampStep, "no change clicked");
        check(rig.heapUses == 0, "coming and going asks nothing of the heap");
    }

    [[nodiscard]] double Loudest(const std::vector<float>& heard, const std::size_t begin = 0)
    {
        double loudest = 0.0;
        for (std::size_t sample = begin * 2; sample < heard.size(); ++sample)
            loudest = std::max(loudest, std::abs(static_cast<double>(heard[sample])));
        return loudest;
    }

    void AReverbRingsOnAndForgets(Checks& check)
    {
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, Impulse(ImpulseFrame + 1));
        const BusId bus = MustMakeBus(check, rig.mixer);
        const EffectId reverb = MustAdd(check, rig.mixer, bus, EffectKind::Reverb);
        MustSet(check, rig.mixer, reverb, EffectParameter::WetDecibels, 0.0F);
        static_cast<void>(rig.mixer.StartVoice(StartOf(source, bus)));
        static_cast<void>(rig.RenderMany(Block, 3));
        check(!rig.mixer.SetBusMuted(bus, true), "the bus is muted");
        rig.mixer.Collect();
        check(rig.mixer.LiveVoices() == 0, "the sound is over");
        check(Loudest(rig.RenderMany(Block, 8), Block) > 0.01, "the room rings on after the sound and through the mute");
        check(!rig.mixer.SetEffectBypassed(reverb, true), "the reverb is bypassed");
        check(Loudest(rig.RenderMany(Block, 4), Block) == 0.0, "then nothing is left");
        check(!rig.mixer.SetEffectBypassed(reverb, false), "and is taken back");
        check(Loudest(rig.RenderMany(Block, 40)) == 0.0, "without the sound from before");

        // A tail that falls below every number that counts ends in silence, not in ever smaller numbers.
        check(!rig.mixer.SetBusMuted(bus, false), "the bus is heard");
        static_cast<void>(rig.mixer.StartVoice(StartOf(source, bus)));
        check(Loudest(rig.RenderMany(Block, 40)) > 0.0, "the room answers again");
        static_cast<void>(rig.RenderMany(Block, BlocksOf(static_cast<std::size_t>(Rate) * 25)));
        check(Loudest(rig.RenderMany(Block, 40)) == 0.0, "and ends");
    }

    void EffectsStayOnTheirBus(Checks& check)
    {
        constexpr std::size_t Frames = 8192;
        const std::vector<float> sound = Impulse(Frames);
        MixerRig rig(Rate);
        MemoryMixerSource source(2, Rate, sound);
        const BusId parent = MustMakeBus(check, rig.mixer);
        const BusId child = MustMakeBus(check, rig.mixer, parent);
        const BusId sibling = MustMakeBus(check, rig.mixer, parent);
        const auto play = [&](const BusId bus)
        {
            static_cast<void>(rig.mixer.StartVoice(StartOf(source, bus)));
            std::vector<float> heard = rig.RenderMany(Block, BlocksOf(Frames));
            rig.mixer.Collect();
            return heard;
        };
        MustSet(check, rig.mixer, MustAdd(check, rig.mixer, child, EffectKind::LowPass), EffectParameter::CutoffHz, 1000.0F);
        check(play(sibling) == sound, "the bus beside has nothing of it");
        check(play(parent) == sound, "the bus above plays its own sounds without it");
        const std::vector<float> low = play(child);
        check(Near(LevelAt(low, 1000.0, Rate), -3.0, 0.1), "the bus itself has it");
        // Two on the way to the master add up.
        MustSet(check, rig.mixer, MustAdd(check, rig.mixer, parent, EffectKind::LowPass), EffectParameter::CutoffHz, 1000.0F);
        check(Near(LevelAt(play(child), 1000.0, Rate), -6.0, 0.2), "the effects above it come on top");
        // On one bus too.
        MustSet(check, rig.mixer, MustAdd(check, rig.mixer, child, EffectKind::HighPass), EffectParameter::CutoffHz, 1000.0F);
        const std::vector<float> band = play(child);
        check(LevelAt(band, 250.0, Rate) < -23.0 && LevelAt(band, 4000.0, Rate) < -90.0, "and several on one bus work together");

        check(!rig.mixer.SetBusVolume(child, 0.5F), "the bus is turned down");
        check(Near(LevelAt(play(child), 1000.0, Rate), -12.0, 0.3), "the volume counts with effects as without");
    }

    void WhatIsWrongIsRefused(Checks& check)
    {
        Limits limits;
        limits.effects = 3;
        limits.commands = 8;
        MixerRig rig(Rate, limits);
        AudioMixer& mixer = rig.mixer;
        const EffectId low = MustAdd(check, mixer, BusId{}, EffectKind::LowPass);
        check(mixer.SetEffectParameter(low, EffectParameter::WetDecibels, 0.0F).has_value(), "a filter has no wet level");
        for (const float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()})
            check(mixer.SetEffectParameter(low, EffectParameter::CutoffHz, value).has_value(), "a value must be a number");
        check(std::holds_alternative<std::string>(mixer.AddEffect(BusId{}, static_cast<EffectKind>(200))), "there is no such kind");
        check(std::holds_alternative<std::string>(mixer.AddEffect(BusId{9, 1}, EffectKind::Reverb)), "there is no such bus");
        check(!mixer.IsEffectLive(EffectId{}) && !mixer.IsEffectLive(EffectId{900, 1}), "an id that names nothing is not live");
        mixer.RemoveEffect(EffectId{900, 1});

        const EffectId high = MustAdd(check, mixer, BusId{}, EffectKind::HighPass);
        static_cast<void>(MustAdd(check, mixer, BusId{}, EffectKind::Reverb));
        check(std::holds_alternative<std::string>(mixer.AddEffect(BusId{}, EffectKind::Reverb)), "one more than there is room for is refused");
        mixer.RemoveEffect(high);
        check(std::holds_alternative<std::string>(mixer.AddEffect(BusId{}, EffectKind::Reverb)), "its room is taken until it has gone");
        static_cast<void>(rig.Render(Block));
        const EffectId next = MustAdd(check, mixer, BusId{}, EffectKind::Reverb);
        check(next.slot == high.slot && !(next == high) && !mixer.IsEffectLive(high), "then another has it, under another id");

        // Nothing renders, so the queue fills up; a removal still arrives.
        int taken = 0;
        while (!mixer.SetEffectParameter(low, EffectParameter::CutoffHz, 500.0F))
            ++taken;
        check(taken > 0 && mixer.SetEffectBypassed(low, true).has_value(), "a change that does not fit is refused");
        mixer.RemoveEffect(low);
        mixer.RemoveEffect(next);
        for (int turn = 0; turn < 3; ++turn)
        {
            static_cast<void>(rig.Render(Block));
            mixer.Collect();
        }
        static_cast<void>(MustAdd(check, mixer, BusId{}, EffectKind::LowPass));
        static_cast<void>(MustAdd(check, mixer, BusId{}, EffectKind::LowPass));
        check(rig.heapUses == 0, "nothing of it asks the mixer's thread for heap");
    }

    void EffectsEndWithTheirBus(Checks& check)
    {
        Limits limits;
        limits.effects = 2;
        MixerRig rig(Rate, limits);
        const std::vector<float> sound = Sine(Rate, 200.0);
        MemoryMixerSource source(2, Rate, sound);
        // Each round fills the room: destroyed before the mixer's thread saw it, while it leaves, and at rest.
        for (int round = 0; round < 60; ++round)
        {
            const BusId bus = MustMakeBus(check, rig.mixer);
            const EffectId first = MustAdd(check, rig.mixer, bus, EffectKind::Reverb);
            const EffectId second = MustAdd(check, rig.mixer, bus, EffectKind::HighPass);
            MustSet(check, rig.mixer, second, EffectParameter::CutoffHz, 5000.0F);
            if (round % 3 != 0)
                static_cast<void>(rig.RenderMany(Block, 2));
            if (round % 2 == 0)
                rig.mixer.RemoveEffect(first);
            if (round % 4 == 0)
                static_cast<void>(rig.Render(16));
            rig.mixer.DestroyBus(bus);
            rig.mixer.RemoveEffect(second);
            check(!rig.mixer.IsEffectLive(first) && !rig.mixer.IsEffectLive(second), "the effects of a destroyed bus are gone");
            static_cast<void>(rig.Render(Block));
            rig.mixer.Collect();
        }
        const BusId bus = MustMakeBus(check, rig.mixer);
        MustSet(check, rig.mixer, MustAdd(check, rig.mixer, bus, EffectKind::HighPass), EffectParameter::CutoffHz, 5000.0F);
        static_cast<void>(rig.mixer.StartVoice(StartOf(source, bus)));
        check(Loudest(rig.RenderMany(Block, 8), Block * 4) < 0.01, "the sound goes through the effect");
        rig.mixer.DestroyBus(bus);
        check(IsSound(rig.RenderMany(Block, 8), 0, sound, Block * 8), "and on without it when the bus is gone");
    }

    void ANewRateKeepsTheEffects(Checks& check)
    {
        constexpr std::size_t Frames = 8192;
        MixerRig rig(Rate);
        AudioMixer& mixer = rig.mixer;
        const EffectId gone = MustAdd(check, mixer, BusId{}, EffectKind::Reverb);
        const EffectId low = MustAdd(check, mixer, BusId{}, EffectKind::LowPass);
        const EffectId off = MustAdd(check, mixer, BusId{}, EffectKind::HighPass);
        MustSet(check, mixer, low, EffectParameter::CutoffHz, 1000.0F);
        MustSet(check, mixer, off, EffectParameter::CutoffHz, 9000.0F);
        check(!mixer.SetEffectBypassed(off, true), "one is bypassed");
        static_cast<void>(rig.Render(Block));
        // On its way out when the rate changes, and changes the mixer's thread has not seen.
        mixer.RemoveEffect(gone);
        MustSet(check, mixer, low, EffectParameter::CutoffHz, 2000.0F);
        constexpr int NewRate = 96000;
        mixer.Configure(NewRate);
        check(mixer.IsEffectLive(low) && mixer.IsEffectLive(off) && !mixer.IsEffectLive(gone), "the effects outlive the rate");
        MemoryMixerSource source(2, NewRate, Impulse(Frames));
        static_cast<void>(mixer.StartVoice(StartOf(source)));
        const std::vector<float> heard = rig.RenderMany(Block, BlocksOf(Frames));
        check(Near(LevelAt(heard, 2000.0, NewRate), -3.0, 0.1), "with the values set last, right for the new rate");
        check(Near(LevelAt(heard, 500.0, NewRate), 0.0, 0.1), "and the bypassed one still bypassed");
        // The room of the one that left with the old rate is free.
        std::size_t added = 0;
        while (std::holds_alternative<EffectId>(mixer.AddEffect(BusId{}, EffectKind::LowPass)))
            ++added;
        check(added == Limits{}.effects - 2, "no room is lost");
    }

    void WhatIsNoNumberDoesNotStay(Checks& check)
    {
        for (const EffectKind kind : {EffectKind::LowPass, EffectKind::HighPass, EffectKind::Reverb})
        {
            MixerRig rig(Rate);
            std::vector<float> broken = Impulse(Rate);
            broken[ImpulseFrame * 2] = std::numeric_limits<float>::quiet_NaN();
            MemoryMixerSource source(2, Rate, std::move(broken));
            const EffectId effect = MustAdd(check, rig.mixer, BusId{}, kind);
            if (kind == EffectKind::Reverb)
                MustSet(check, rig.mixer, effect, EffectParameter::WetDecibels, 0.0F);
            static_cast<void>(rig.mixer.StartVoice(StartOf(source)));
            static_cast<void>(rig.RenderMany(Block, 6));
            const std::vector<float> after = rig.RenderMany(Block, 60);
            check(std::ranges::all_of(after, [](const float sample) { return std::isfinite(sample); }),
                  "a broken sample does not silence the bus for good");
        }
    }

    // A small random sequence, the same every run.
    class Dice final
    {
    public:
        [[nodiscard]] std::uint32_t Below(const std::uint32_t end) noexcept
        {
            state_ = state_ * 1664525U + 1013904223U;
            return static_cast<std::uint32_t>((static_cast<std::uint64_t>(state_) * end) >> 32U);
        }

    private:
        std::uint32_t state_{7};
    };

    // Everything a program can do to effects, in any order, with all the room in use.
    void AnyOrderHolds(Checks& check)
    {
        constexpr int Turns = 20000;
        Limits limits;
        limits.effects = 12;
        limits.buses = 4;
        limits.commands = 32;
        MixerRig rig(Rate, limits);
        MemoryMixerSource source(2, Rate, Sine(Rate * 4, 300.0, 0.1F));
        std::array<BusId, 5> buses{};
        std::vector<EffectId> effects;
        Dice dice;
        double loudest = 0.0;
        int refused = 0, added = 0;
        const auto change = [&](const std::uint32_t action)
        {
            const EffectId any = effects.empty() ? EffectId{} : effects[dice.Below(static_cast<std::uint32_t>(effects.size()))];
            BusId& bus = buses[dice.Below(static_cast<std::uint32_t>(buses.size()))];
            if (action < 5)
            {
                const auto made = rig.mixer.AddEffect(bus, static_cast<EffectKind>(dice.Below(3)));
                refused += std::holds_alternative<std::string>(made) ? 1 : 0;
                if (const EffectId* const id = std::get_if<EffectId>(&made))
                {
                    effects.push_back(*id);
                    ++added;
                }
            }
            else if (action < 9)
                rig.mixer.RemoveEffect(any);
            else if (action < 13)
                static_cast<void>(rig.mixer.SetEffectBypassed(any, dice.Below(2) == 0));
            else if (action < 17)
                static_cast<void>(rig.mixer.SetEffectParameter(any, EffectParameter::CutoffHz, static_cast<float>(dice.Below(23000))));
            else if (action < 19)
                static_cast<void>(rig.mixer.SetEffectParameter(any, EffectParameter::WetDecibels, -static_cast<float>(dice.Below(90))));
            else if (&bus != &buses[0])
            {
                rig.mixer.DestroyBus(bus);
                const auto made = rig.mixer.CreateBus(buses[0]);
                bus = std::holds_alternative<BusId>(made) ? std::get<BusId>(made) : bus;
            }
        };
        for (int turn = 0; turn < Turns; ++turn)
        {
            change(dice.Below(20));
            if (dice.Below(3) == 0)
                static_cast<void>(rig.mixer.StartVoice(StartOf(source, buses[dice.Below(5)])));
            if (dice.Below(2) == 0)
            {
                const std::span<const float> heard = rig.Render(1 + dice.Below(Block));
                for (const float sample : heard)
                    loudest = std::isfinite(sample) ? std::max(loudest, std::abs(static_cast<double>(sample))) : 1.0e9;
                rig.mixer.Collect();
            }
            if (dice.Below(2000) == 0)
                rig.mixer.Configure(dice.Below(2) == 0 ? 44100 : Rate);
            std::erase_if(effects, [&](const EffectId effect) { return !rig.mixer.IsEffectLive(effect); });
        }
        check(added > 1000 && refused > 0, "effects came and went with all the room in use");
        // 256 voices of 0.1, each through a few effects.
        check(loudest > 0.0 && loudest < 256.0, "and the sound stayed whole");
        for (const EffectId effect : effects)
            rig.mixer.RemoveEffect(effect);
        for (int turn = 0; turn < 8; ++turn)
        {
            static_cast<void>(rig.Render(Block));
            rig.mixer.Collect();
        }
        std::size_t room = 0;
        while (std::holds_alternative<EffectId>(rig.mixer.AddEffect(BusId{}, EffectKind::LowPass)))
            ++room;
        check(room == limits.effects, "no room is lost (" + std::to_string(room) + ")");
        check(rig.heapUses == 0, "the mixer's thread asks nothing of the heap");
    }

    // The mixer's thread renders without a pause while this one makes, changes and lets go of effects: none is deleted
    // while it still sounds.
    void TwoThreadsHold(Checks& check)
    {
        constexpr std::chrono::milliseconds Length{1000};
        Limits limits;
        limits.effects = 8;
        MixerRig rig(Rate, limits);
        MemoryMixerSource source(2, Rate, Sine(Rate * 4, 300.0, 0.1F));
        std::atomic<bool> stop{};
        std::uint64_t blocks = 0;
        bool whole = true;
        std::thread renders([&]
        {
            while (!stop.load(std::memory_order_acquire))
            {
                for (const float sample : rig.Render(32))
                    whole = whole && std::isfinite(sample);
                ++blocks;
            }
        });
        Dice dice;
        BusId bus{};
        std::uint64_t added = 0;
        const auto end = std::chrono::steady_clock::now() + Length;
        while (std::chrono::steady_clock::now() < end)
        {
            if (rig.mixer.LiveVoices() == 0)
                static_cast<void>(rig.mixer.StartVoice(StartOf(source, bus)));
            const auto made = rig.mixer.AddEffect(bus, static_cast<EffectKind>(dice.Below(3)));
            if (const EffectId* const effect = std::get_if<EffectId>(&made))
            {
                ++added;
                static_cast<void>(rig.mixer.SetEffectParameter(*effect, EffectParameter::WetDecibels, 0.0F));
                static_cast<void>(rig.mixer.SetEffectParameter(*effect, EffectParameter::CutoffHz, 500.0F));
                static_cast<void>(rig.mixer.SetEffectBypassed(*effect, dice.Below(2) == 0));
                if (dice.Below(4) != 0)
                    rig.mixer.RemoveEffect(*effect);
            }
            if (dice.Below(8) == 0)
            {
                rig.mixer.DestroyBus(bus);
                const auto next = rig.mixer.CreateBus(BusId{});
                bus = std::holds_alternative<BusId>(next) ? std::get<BusId>(next) : BusId{};
            }
            rig.mixer.Collect();
        }
        stop.store(true, std::memory_order_release);
        renders.join();
        std::cout << "  two threads: " << added << " effects in " << blocks << " blocks\n";
        check(added > 100 && blocks > 100, "effects came and went while the mixer rendered");
        check(whole, "and the sound stayed whole");
    }

    // Three effects on each of five buses, as a chart that uses everything has them, and all the room full of the
    // costliest one.
    void TellsWhatEffectsCost(Checks& check)
    {
        constexpr std::size_t Seconds = 4;
        const auto measure = [&](const std::size_t buses, const std::span<const EffectKind> kinds, const bool bypassed)
        {
            MixerRig rig(Rate);
            MemoryMixerSource source(2, Rate, Sine(Rate * (Seconds + 1), 300.0, 0.1F));
            for (std::size_t made = 0; made < buses; ++made)
            {
                const BusId bus = MustMakeBus(check, rig.mixer);
                for (const EffectKind kind : kinds)
                    check(!rig.mixer.SetEffectBypassed(MustAdd(check, rig.mixer, bus, kind), bypassed), "bypassed or not");
                static_cast<void>(rig.mixer.StartVoice(StartOf(source, bus)));
            }
            const auto begin = std::chrono::steady_clock::now();
            for (std::size_t block = 0; block < BlocksOf(Rate * Seconds); ++block)
                static_cast<void>(rig.Render(Block));
            const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - begin;
            return took.count() / static_cast<double>(Seconds);
        };
        constexpr std::array All{EffectKind::LowPass, EffectKind::HighPass, EffectKind::Reverb};
        constexpr std::array Room{EffectKind::Reverb};
        const double none = measure(5, {}, false), bypassed = measure(5, All, true), all = measure(5, All, false);
        const double full = measure(Limits{}.effects, Room, false);
        std::cout << "  ms for a second of sound: 5 buses " << none << ", with 15 effects bypassed " << bypassed << ", with them "
                  << all << ", 64 reverbs " << full << '\n';
#ifdef NDEBUG
        // A debug build steps through every sample's helpers; its time says nothing about the program's.
        check(full < 1000.0, "all the room full of reverbs still mixes faster than it plays");
#endif
    }
}

int TestEffects()
{
    Checks check;
    FiltersTakeAwayWhatTheyShould(check);
    ACutoffMovesWithoutAClick(check);
    AReverbAddsARoom(check);
    EffectsComeAndGoWithoutAClick(check);
    AReverbRingsOnAndForgets(check);
    EffectsStayOnTheirBus(check);
    WhatIsWrongIsRefused(check);
    EffectsEndWithTheirBus(check);
    ANewRateKeepsTheEffects(check);
    WhatIsNoNumberDoesNotStay(check);
    AnyOrderHolds(check);
    TwoThreadsHold(check);
    TellsWhatEffectsCost(check);
    return check.Failures();
}
