#include "Mixer/Effects/ReverbEffect.h"

#include "Mixer/FixedStorage.h"
#include "Mixer/GainRamp.h"
#include "Output/AudioOutput.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>

namespace PhantomAudio
{
namespace
{
    // Seconds for the tail to fall by 60 dB, for low sounds and at BrightHz.
    constexpr double DecaySeconds = 1.5, BrightDecaySeconds = 0.75;
    constexpr double BrightHz = 5000.0;
    // The three decades of amplitude in 60 dB.
    constexpr double DecayDecades = 3.0;

    // Smears the sound before anything is taken from it, so that a hit comes back as a wash and not as single echoes.
    constexpr std::array DiffuserSeconds{0.0047, 0.0031, 0.0013};
    constexpr float DiffuserGain = 0.6F;

    struct Reflection
    {
        double seconds{};
        float gain{};
    };
    // Early reflections of each side, at different times with different signs: the sides are not alike.
    using Reflections = std::array<Reflection, 9>;
    constexpr Reflections LeftReflections{{{0.0200, 0.33F}, {0.0273, -0.46F}, {0.0339, 0.52F}, {0.0417, 0.45F},
                                           {0.0491, -0.39F}, {0.0583, 0.36F}, {0.0669, -0.34F}, {0.0781, -0.33F},
                                           {0.0887, 0.26F}}};
    constexpr Reflections RightReflections{{{0.0200, -0.33F}, {0.0261, -0.46F}, {0.0353, -0.52F}, {0.0403, 0.45F},
                                            {0.0517, 0.39F}, {0.0571, 0.36F}, {0.0697, 0.34F}, {0.0763, -0.33F},
                                            {0.0901, -0.26F}}};
    constexpr double ReflectionsEndSeconds = 0.0901;

    // The tail: lines of different lengths that feed one another without loss, so only their own fall ends it.
    constexpr double TailSeconds = 0.040;
    constexpr std::size_t LineCount = 8;
    constexpr std::array<double, LineCount> LineSeconds{0.0297, 0.0343, 0.0389, 0.0441, 0.0503, 0.0569, 0.0637, 0.0713};
    // Two rows of a Hadamard matrix: the sides hear the same lines and are still unlike each other.
    constexpr std::array<float, LineCount> LeftSigns{1, -1, 1, -1, 1, -1, 1, -1};
    constexpr std::array<float, LineCount> RightSigns{1, 1, -1, -1, 1, 1, -1, -1};
    constexpr float TailGain = 0.25F;

    constexpr float DecibelsPerDecade = 20.0F;

    [[nodiscard]] std::size_t FramesOf(const double seconds, const int sampleRate) noexcept
    {
        return static_cast<std::size_t>(std::max(1LL, std::llround(seconds * sampleRate)));
    }

    // The last samples of a signal, as many as asked for once.
    class DelayLine final
    {
    public:
        void Resize(const std::size_t frames)
        {
            samples_ = FixedArray<float>(frames);
            next_ = 0;
        }
        void Clear() noexcept { std::ranges::fill(samples_, 0.0F); }
        void Push(const float sample) noexcept
        {
            samples_[next_] = sample;
            next_ = next_ + 1 == samples_.size() ? 0 : next_ + 1;
        }
        // The sample pushed as many pushes ago as the line is long.
        [[nodiscard]] float Oldest() const noexcept { return samples_[next_]; }
        // The sample pushed `back` pushes ago; 1 is the last one, the line's length the oldest.
        [[nodiscard]] float Before(const std::size_t back) const noexcept
        {
            return samples_[next_ >= back ? next_ - back : next_ + samples_.size() - back];
        }

    private:
        FixedArray<float> samples_;
        // Where the next sample goes, over the oldest one.
        std::size_t next_{};
    };

    // Passes every frequency at the same level, spread out in time.
    class Diffuser final
    {
    public:
        void Resize(const std::size_t frames) { line_.Resize(frames); }
        void Clear() noexcept { line_.Clear(); }
        [[nodiscard]] float Pass(const float in) noexcept
        {
            const float held = line_.Oldest();
            const float kept = in + DiffuserGain * held;
            line_.Push(kept);
            return held - DiffuserGain * kept;
        }

    private:
        DelayLine line_;
    };

    // One line of the tail. What comes out has fallen by as much as its time in the line asks for, high sounds more.
    class TailLine final
    {
    public:
        void Configure(const double seconds, const int sampleRate)
        {
            line_.Resize(FramesOf(seconds, sampleRate));
            const double fall = std::pow(10.0, -DecayDecades * seconds / DecaySeconds);
            const double brightFall = std::pow(10.0, -DecayDecades * seconds / BrightDecaySeconds);
            // The one-pole low-pass (1 - p) / (1 - p / z) that is brightFall / fall at BrightHz, solved for its pole.
            const double square = std::pow(brightFall / fall, 2.0);
            const double turn = std::cos(2.0 * std::numbers::pi * std::min(BrightHz / sampleRate, 0.5));
            const double half = (1.0 - square * turn) / (1.0 - square);
            pole_ = static_cast<float>(half - std::sqrt(half * half - 1.0));
            gain_ = static_cast<float>(fall) * (1.0F - pole_);
            smooth_ = 0.0F;
        }
        void Clear() noexcept
        {
            line_.Clear();
            smooth_ = 0.0F;
        }
        [[nodiscard]] float Take() noexcept
        {
            smooth_ = gain_ * line_.Oldest() + pole_ * smooth_;
            return smooth_;
        }
        void Give(const float sample) noexcept { line_.Push(sample); }

    private:
        DelayLine line_;
        float gain_{}, pole_{}, smooth_{};
    };

    struct Sides
    {
        float left{}, right{};
    };

    class ReverbEffect final : public IMixerEffect
    {
    public:
        void Configure(const int sampleRate) override
        {
            for (std::size_t index = 0; index < diffusers_.size(); ++index)
                diffusers_[index].Resize(FramesOf(DiffuserSeconds[index], sampleRate));
            // One frame more than the furthest reflection: the frame going in is the first one back.
            past_.Resize(FramesOf(ReflectionsEndSeconds, sampleRate) + 1);
            for (std::size_t index = 0; index < leftBack_.size(); ++index)
            {
                leftBack_[index] = FramesOf(LeftReflections[index].seconds, sampleRate) + 1;
                rightBack_[index] = FramesOf(RightReflections[index].seconds, sampleRate) + 1;
            }
            tailBack_ = FramesOf(TailSeconds, sampleRate) + 1;
            for (std::size_t index = 0; index < LineCount; ++index)
                lines_[index].Configure(LineSeconds[index], sampleRate);
        }
        void SetValue(const float value, const bool atOnce) noexcept override
        {
            wet_.Aim(value > SilentWetDecibels ? std::pow(10.0F, value / DecibelsPerDecade) : 0.0F, atOnce);
        }
        void Process(float* const samples, const std::uint32_t frames) noexcept override
        {
            float sum = 0.0F;
            for (std::uint32_t frame = 0; frame < frames; ++frame)
            {
                float* const sides = samples + static_cast<std::size_t>(frame) * AudioOutputChannels;
                float in = 0.5F * (sides[0] + sides[1]);
                for (Diffuser& diffuser : diffusers_)
                    in = diffuser.Pass(in);
                past_.Push(in);
                const Sides early = Early();
                const Sides tail = Tail(past_.Before(tailBack_));
                const float wet = wet_.Next();
                sides[0] += wet * (early.left + tail.left);
                sides[1] += wet * (early.right + tail.right);
                sum += early.left + tail.left + in;
            }
            // A sample that was no number goes round in the lines for good.
            if (!std::isfinite(sum))
                Clear();
        }
        void Clear() noexcept override
        {
            for (Diffuser& diffuser : diffusers_)
                diffuser.Clear();
            past_.Clear();
            for (TailLine& line : lines_)
                line.Clear();
        }

    private:
        [[nodiscard]] Sides Early() const noexcept
        {
            Sides early;
            for (std::size_t index = 0; index < leftBack_.size(); ++index)
            {
                early.left += LeftReflections[index].gain * past_.Before(leftBack_[index]);
                early.right += RightReflections[index].gain * past_.Before(rightBack_[index]);
            }
            return early;
        }
        [[nodiscard]] Sides Tail(const float in) noexcept
        {
            std::array<float, LineCount> taken;
            float all = 0.0F;
            Sides tail;
            for (std::size_t index = 0; index < LineCount; ++index)
            {
                taken[index] = lines_[index].Take();
                all += taken[index];
                tail.left += LeftSigns[index] * taken[index];
                tail.right += RightSigns[index] * taken[index];
            }
            // A Householder reflection: every line feeds every other one, and the energy stays the same.
            const float shared = all * 2.0F / static_cast<float>(LineCount);
            for (std::size_t index = 0; index < LineCount; ++index)
                lines_[index].Give(in + taken[index] - shared);
            return {tail.left * TailGain, tail.right * TailGain};
        }

        std::array<Diffuser, DiffuserSeconds.size()> diffusers_;
        // What the diffusers gave: the reflections and the tail are taken from it.
        DelayLine past_;
        std::array<std::size_t, std::tuple_size_v<Reflections>> leftBack_{}, rightBack_{};
        std::size_t tailBack_{1};
        std::array<TailLine, LineCount> lines_;
        GainRamp wet_{0.0F, 0.0F, 0};
    };
}

std::unique_ptr<IMixerEffect> MakeReverbEffect()
{
    return std::make_unique<ReverbEffect>();
}
} // namespace PhantomAudio
