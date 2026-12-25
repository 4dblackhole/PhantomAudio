#include "Mixer/Effects/CutoffEffects.h"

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
    // The highest cutoff a rate can hold, as a part of the rate: just under half of it.
    constexpr double HighestCutoffOfRate = 0.49;

    // A second-order filter as two integrators (a state variable filter solved for its zero-delay feedback). Unlike a
    // biquad it stays stable and keeps its level while its cutoff moves, and holds low cutoffs in float.
    struct Stage
    {
        float band{}, low{};
    };
    struct StageWeights
    {
        float damping{}, input{}, band{}, low{};
    };
    struct StageOutputs
    {
        float low{}, high{};
    };

    // `cutoff` is tan(pi * cutoff / rate); `damping` is 1 / Q.
    [[nodiscard]] StageWeights WeightsOf(const float cutoff, const float damping) noexcept
    {
        const float input = 1.0F / (1.0F + cutoff * (cutoff + damping));
        const float band = cutoff * input;
        return {damping, input, band, cutoff * band};
    }

    [[nodiscard]] StageOutputs Advance(Stage& stage, const StageWeights& weights, const float in) noexcept
    {
        const float rest = in - stage.low;
        const float band = weights.input * stage.band + weights.band * rest;
        const float low = stage.low + weights.band * stage.band + weights.low * rest;
        stage.band = 2.0F * band - stage.band;
        stage.low = 2.0F * low - stage.low;
        return {low, in - weights.damping * band - low};
    }

    // The cutoff as the stages take it. It moves by equal ratios, which are equal steps to the ear.
    class CutoffRamp final
    {
    public:
        void Configure(const int sampleRate) noexcept { rate_ = sampleRate; }
        void Aim(const float hertz, const bool atOnce) noexcept
        {
            const double part = std::min(static_cast<double>(hertz) / rate_, HighestCutoffOfRate);
            target_ = static_cast<float>(std::tan(std::numbers::pi * part));
            remaining_ = atOnce || level_ == target_ ? 0 : MixerRampFrames;
            if (remaining_ == 0)
                level_ = target_;
            else
                ratio_ = std::pow(target_ / level_, 1.0F / static_cast<float>(MixerRampFrames));
        }
        [[nodiscard]] bool IsMoving() const noexcept { return remaining_ != 0; }
        [[nodiscard]] float Level() const noexcept { return level_; }
        void Step() noexcept
        {
            --remaining_;
            level_ = remaining_ == 0 ? target_ : level_ * ratio_;
        }

    private:
        int rate_{1};
        float level_{1.0F}, target_{1.0F}, ratio_{1.0F};
        std::uint32_t remaining_{};
    };

    struct LowPassShape
    {
        // 1 / Q of the two halves of a Butterworth filter of the 4th order.
        static constexpr std::array Dampings{1.8477591F, 0.7653669F};
        [[nodiscard]] static float Pick(const StageOutputs& outputs) noexcept { return outputs.low; }
    };
    struct HighPassShape
    {
        static constexpr std::array Dampings{1.0F};
        [[nodiscard]] static float Pick(const StageOutputs& outputs) noexcept { return outputs.high; }
    };

    // Stages in a row for each side, all at one cutoff.
    template <class Shape>
    class CutoffEffect final : public IMixerEffect
    {
    public:
        void Configure(const int sampleRate) override
        {
            cutoff_.Configure(sampleRate);
            Clear();
        }
        void SetValue(const float value, const bool atOnce) noexcept override
        {
            cutoff_.Aim(value, atOnce);
            Weigh();
        }
        void Process(float* const samples, const std::uint32_t frames) noexcept override
        {
            for (std::uint32_t frame = 0; frame < frames; ++frame)
            {
                if (cutoff_.IsMoving())
                {
                    cutoff_.Step();
                    Weigh();
                }
                float* const sides = samples + static_cast<std::size_t>(frame) * AudioOutputChannels;
                sides[0] = Pass(0, sides[0]);
                sides[1] = Pass(1, sides[1]);
            }
            if (!IsFinite())
                Clear();
        }
        void Clear() noexcept override { stages_ = {}; }

    private:
        static constexpr std::size_t StageCount = Shape::Dampings.size();

        void Weigh() noexcept
        {
            for (std::size_t stage = 0; stage < StageCount; ++stage)
                weights_[stage] = WeightsOf(cutoff_.Level(), Shape::Dampings[stage]);
        }
        [[nodiscard]] float Pass(const std::size_t side, float sample) noexcept
        {
            for (std::size_t stage = 0; stage < StageCount; ++stage)
                sample = Shape::Pick(Advance(stages_[side][stage], weights_[stage], sample));
            return sample;
        }
        // A sample that was no number stays in the integrators for good.
        [[nodiscard]] bool IsFinite() const noexcept
        {
            float sum = 0.0F;
            for (const auto& side : stages_)
            {
                for (const Stage& stage : side)
                    sum += stage.band + stage.low;
            }
            return std::isfinite(sum);
        }

        CutoffRamp cutoff_;
        std::array<StageWeights, StageCount> weights_{};
        std::array<std::array<Stage, StageCount>, AudioOutputChannels> stages_{};
    };
}

std::unique_ptr<IMixerEffect> MakeLowPassEffect()
{
    return std::make_unique<CutoffEffect<LowPassShape>>();
}

std::unique_ptr<IMixerEffect> MakeHighPassEffect()
{
    return std::make_unique<CutoffEffect<HighPassShape>>();
}
} // namespace PhantomAudio
