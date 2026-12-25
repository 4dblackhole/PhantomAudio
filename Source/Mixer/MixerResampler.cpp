#include "Mixer/MixerResampler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <emmintrin.h>
#include <numbers>
#include <span>

namespace PhantomAudio
{
namespace
{
    // Fractions of a frame the narrow kernel is kept at; between two of them its values are read as a straight line.
    constexpr std::uint32_t Phases = 256;
    constexpr std::uint32_t NarrowTaps = 2 * MixerResampleKernel::ZeroCrossings;
    // Values of the wide kernel's table per zero crossing; between two of them it is read as a straight line.
    constexpr std::uint32_t TableSteps = 512;
    // The Kaiser window's shape: about 80 dB below the pass band past the kernel's transition.
    constexpr double KaiserBeta = 8.0;
    // Samples one SSE register holds.
    constexpr std::size_t Lane = 4;

    // The modified Bessel function of the first kind, order zero, by its power series.
    [[nodiscard]] double BesselI0(const double x) noexcept
    {
        constexpr double Enough = 1e-12;
        double sum = 1.0, term = 1.0;
        for (int k = 1; term > sum * Enough; ++k)
        {
            const double half = x / (2.0 * k);
            term *= half * half;
            sum += term;
        }
        return sum;
    }

    // The kernel at `crossings` zero crossings from its centre.
    [[nodiscard]] double KernelAt(const double crossings) noexcept
    {
        const double reach = std::abs(crossings) / MixerResampleKernel::ZeroCrossings;
        if (reach >= 1.0)
            return 0.0;
        const double window = BesselI0(KaiserBeta * std::sqrt(1.0 - reach * reach)) / BesselI0(KaiserBeta);
        if (crossings == 0.0)
            return window;
        const double angle = std::numbers::pi * crossings;
        return std::sin(angle) / angle * window;
    }

    // Scales the weights to add up to 1, so that a steady level comes out at the level it went in.
    void Normalize(const std::span<float> weights) noexcept
    {
        float sum = 0.0F;
        for (const float weight : weights)
            sum += weight;
        const float scale = 1.0F / sum;
        for (float& weight : weights)
            weight *= scale;
    }

    // The weighted sum of the frames from `first` on, one weight per frame, for each channel.
    void Convolve(const float* const first, const std::uint32_t channels, const std::span<const float> weights, float* const out) noexcept
    {
        const std::size_t taps = weights.size();
        const std::size_t whole = taps - taps % Lane;
        if (channels == 2)
        {
            // Each register holds two frames (left, right, left, right) and adds up both sides at once.
            __m128 sums = _mm_setzero_ps();
            for (std::size_t tap = 0; tap < whole; tap += Lane)
            {
                const __m128 weight = _mm_loadu_ps(weights.data() + tap);
                const __m128 early = _mm_mul_ps(_mm_loadu_ps(first + tap * 2), _mm_unpacklo_ps(weight, weight));
                const __m128 late = _mm_mul_ps(_mm_loadu_ps(first + tap * 2 + Lane), _mm_unpackhi_ps(weight, weight));
                sums = _mm_add_ps(sums, _mm_add_ps(early, late));
            }
            sums = _mm_add_ps(sums, _mm_movehl_ps(sums, sums));
            std::array<float, Lane> sides;
            _mm_storeu_ps(sides.data(), sums);
            for (std::size_t tap = whole; tap < taps; ++tap)
            {
                sides[0] += weights[tap] * first[tap * 2];
                sides[1] += weights[tap] * first[tap * 2 + 1];
            }
            out[0] = sides[0];
            out[1] = sides[1];
            return;
        }
        if (channels == 1)
        {
            __m128 sums = _mm_setzero_ps();
            for (std::size_t tap = 0; tap < whole; tap += Lane)
                sums = _mm_add_ps(sums, _mm_mul_ps(_mm_loadu_ps(first + tap), _mm_loadu_ps(weights.data() + tap)));
            std::array<float, Lane> parts;
            _mm_storeu_ps(parts.data(), sums);
            float sum = (parts[0] + parts[1]) + (parts[2] + parts[3]);
            for (std::size_t tap = whole; tap < taps; ++tap)
                sum += weights[tap] * first[tap];
            out[0] = sum;
            return;
        }
        for (std::uint32_t channel = 0; channel < channels; ++channel)
        {
            float sum = 0.0F;
            const float* sample = first + channel;
            for (const float weight : weights)
            {
                sum += weight * *sample;
                sample += channels;
            }
            out[channel] = sum;
        }
    }
}

MixerResampleKernel::MixerResampleKernel()
    : phases_(static_cast<std::size_t>(Phases + 1) * NarrowTaps),
      table_(static_cast<std::size_t>(ZeroCrossings) * TableSteps + 2)
{
    for (std::size_t phase = 0; phase <= Phases; ++phase)
    {
        const std::span<float> row{phases_.data() + phase * NarrowTaps, NarrowTaps};
        // Tap 0 is the frame ZeroCrossings - 1 before the position's frame.
        const double position = static_cast<double>(ZeroCrossings - 1) + static_cast<double>(phase) / Phases;
        for (std::size_t tap = 0; tap < NarrowTaps; ++tap)
            row[tap] = static_cast<float>(KernelAt(static_cast<double>(tap) - position));
        Normalize(row);
    }
    for (std::size_t index = 0; index < table_.size(); ++index)
        table_[index] = static_cast<float>(KernelAt(static_cast<double>(index) / TableSteps));
}

std::uint32_t MixerResampleKernel::WingFrames(const double step) noexcept
{
    const double widening = std::clamp(step, 1.0, WidestStep);
    return static_cast<std::uint32_t>(std::ceil(ZeroCrossings * widening));
}

void MixerResampleKernel::FillNarrowWeights(const double fraction, const std::span<float> weights) const noexcept
{
    const auto place = static_cast<float>(fraction * Phases);
    // A fraction just under 1 may round up to a whole frame: it stays in the last row pair.
    const std::size_t phase = std::min<std::size_t>(static_cast<std::size_t>(place), Phases - 1);
    const __m128 between = _mm_set1_ps(place - static_cast<float>(phase));
    const float* const row = phases_.data() + phase * NarrowTaps;
    for (std::size_t tap = 0; tap < NarrowTaps; tap += Lane)
    {
        const __m128 here = _mm_loadu_ps(row + tap);
        const __m128 next = _mm_loadu_ps(row + NarrowTaps + tap);
        _mm_storeu_ps(weights.data() + tap, _mm_add_ps(here, _mm_mul_ps(between, _mm_sub_ps(next, here))));
    }
}

float MixerResampleKernel::FillWideWeights(const double fraction, const double step, const std::span<float> weights) const noexcept
{
    // The kernel is stretched by the step: its cutoff moves from the source's Nyquist frequency to the output's.
    const double scale = 1.0 / std::min(step, WidestStep);
    // Places in the table, four taps at a time: tap 0 is the frame weights.size() / 2 - 1 before the position's frame.
    const auto stride = static_cast<float>(scale * TableSteps);
    const auto firstPlace = static_cast<float>(-(static_cast<double>(weights.size() / 2 - 1) + fraction) * scale * TableSteps);
    const __m128 farthest = _mm_set1_ps(static_cast<float>(ZeroCrossings * TableSteps));
    const __m128 magnitude = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 advance = _mm_set1_ps(stride * Lane);
    __m128 place = _mm_add_ps(_mm_set1_ps(firstPlace), _mm_mul_ps(_mm_setr_ps(0.0F, 1.0F, 2.0F, 3.0F), _mm_set1_ps(stride)));
    __m128 sums = _mm_setzero_ps();
    // A tap count that is no multiple of four is rounded up: the taps past the kernel's reach get a weight of 0, and
    // the room behind `weights` holds them.
    for (std::size_t tap = 0; tap < weights.size(); tap += Lane)
    {
        const __m128 distance = _mm_min_ps(_mm_and_ps(place, magnitude), farthest);
        const __m128i whole = _mm_cvttps_epi32(distance);
        const __m128 between = _mm_sub_ps(distance, _mm_cvtepi32_ps(whole));
        std::array<int, Lane> index;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(index.data()), whole);
        const float* const table = table_.data();
        const __m128 here = _mm_setr_ps(table[index[0]], table[index[1]], table[index[2]], table[index[3]]);
        const __m128 next = _mm_setr_ps(table[index[0] + 1], table[index[1] + 1], table[index[2] + 1], table[index[3] + 1]);
        const __m128 weight = _mm_add_ps(here, _mm_mul_ps(between, _mm_sub_ps(next, here)));
        _mm_storeu_ps(weights.data() + tap, weight);
        sums = _mm_add_ps(sums, weight);
        place = _mm_add_ps(place, advance);
    }
    std::array<float, Lane> parts;
    _mm_storeu_ps(parts.data(), sums);
    // What the result is scaled by, so that a steady level comes out at the level it went in.
    return 1.0F / ((parts[0] + parts[1]) + (parts[2] + parts[3]));
}

void MixerResampleKernel::Interpolate(
    const float* const centre, const std::uint32_t channels, const double fraction, const double step,
    float* const out) const noexcept
{
    const std::size_t wing = WingFrames(step);
    // Room for the widest kernel; FillWideWeights may write up to the next multiple of four taps.
    std::array<float, 2 * WidestWing> room;
    const std::span<float> weights{room.data(), wing * 2};
    const float* const first = centre - static_cast<std::ptrdiff_t>((wing - 1) * channels);
    if (step <= 1.0)
    {
        FillNarrowWeights(fraction, weights);
        Convolve(first, channels, weights, out);
        return;
    }
    const float gain = FillWideWeights(fraction, step, weights);
    Convolve(first, channels, weights, out);
    for (std::uint32_t channel = 0; channel < channels; ++channel)
        out[channel] *= gain;
}

} // namespace PhantomAudio
