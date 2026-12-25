#pragma once

#include "Mixer/FixedStorage.h"

#include <cstdint>
#include <span>

namespace PhantomAudio
{
// Reads a source between its frames: band-limited interpolation with a table of a Kaiser-windowed sinc (the method
// of J. O. Smith, "Digital Audio Resampling Home Page", section "Theory of Operation"). A step above one frame per
// output frame widens the kernel, so what the output rate cannot hold is filtered out instead of folding back.
class MixerResampleKernel final
{
public:
    // Zero crossings of the kernel on each side of its centre: the frames it reaches at a step of one or less.
    static constexpr std::uint32_t ZeroCrossings = 12;
    // The kernel widens with the step up to this one; a larger step is read with this width and may alias.
    static constexpr double WidestStep = 4.0;
    // The most frames the kernel reaches on each side (ZeroCrossings * WidestStep).
    static constexpr std::uint32_t WidestWing = 48;

    MixerResampleKernel();

    // Frames the kernel reaches on each side of a position at that step (source frames per output frame).
    [[nodiscard]] static std::uint32_t WingFrames(double step) noexcept;
    // One output frame, `channels` samples into `out`, at `fraction` (0 up to 1) of a frame past the frame `centre`
    // points at. The interleaved frames around it must be there: WingFrames(step) - 1 before it and WingFrames(step)
    // after it.
    void Interpolate(
        const float* centre, std::uint32_t channels, double fraction, double step, float* out) const noexcept;

private:
    // The kernel's values at the frames around a position: weights.size() / 2 frames on each side. `Narrow` is for a
    // step of one or less. `Wide` is for a step above it, and gives what the weighted sum is scaled by afterwards.
    void FillNarrowWeights(double fraction, std::span<float> weights) const noexcept;
    [[nodiscard]] float FillWideWeights(double fraction, double step, std::span<float> weights) const noexcept;

    // For a step of one or less: the kernel's 2 * ZeroCrossings values at each of Phases + 1 fractions of a frame,
    // every row scaled to add up to 1. A position between two fractions reads between their rows.
    FixedArray<float> phases_;
    // For a wider kernel: its right half, TableSteps values per zero crossing, and one more 0 for the last
    // interpolation.
    FixedArray<float> table_;
};

} // namespace PhantomAudio
