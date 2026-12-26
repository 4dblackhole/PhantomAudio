#pragma once
// Audio feature: a source read at a pace a little off one of its frames per frame of the stream.

#include "Mixer/MixerResampler.h"
#include "Output/AudioOutput.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace PhantomAudio
{
// A device that plays by its own clock takes its frames a little faster or slower than the system clock says, so a
// timeline that must stay with the system clock gives it a little more or less than one of its frames per frame
// (AudioStreamHandover says how much). This stands between the stream and its source: it asks the source for whole
// frames, ahead of what it gives, and gives the stream what lies between them (MixerResampleKernel, the mixer's
// own interpolation, at its narrow width: the pace is within a five-hundredth of 1).
//
// The place the stream is read from can also be moved at once (a device whose clock the pace cannot match): the sound
// fades from the old place to the new one over FadeSeconds, both read at the pace, so nothing in it jumps. For that the
// frames already given are kept for as long as the longest move back.
//
// Begin on the program's thread while no stream renders; the rest on the thread that renders. Render neither locks
// nor allocates.
class PacedSource final
{
public:
    // The pace is taken as no further from 1 than this.
    static constexpr double WidestPace = 1.0 / 512.0;

    // The place is moved by no more than this at once.
    static constexpr double LongestSlipSeconds = 0.002;
    // How long the sound fades from the old place to the new one.
    static constexpr double FadeSeconds = 0.003;

    // Room for blocks of up to `blockFrames` frames, and nothing read ahead: a stream is about to start.
    void Begin(std::uint32_t blockFrames, int sampleRate);

    // Frames by which the source is ahead of the first frame the next block gets: they were asked of the source and
    // are heard that much after the block's first frame.
    [[nodiscard]] double Behind() const noexcept { return static_cast<double>(frames_) - position_; }

    // Fills the block from `source` at `pace` frames of the source per frame. The source is asked for the frames
    // that are missing with the block's times and its skippedFrames; it is asked also when none are, so that what it
    // does at the start of a block is done. `slipFrames` moves the place the block is read from, forward or back, for
    // this block and all after it; one that comes while the sound still fades from the last starts from the new place.
    void Render(IAudioOutputSource& source, const AudioOutputBlock& block, double pace, std::int32_t slipFrames = 0) noexcept;

private:
    void RenderPart(IAudioOutputSource& source, const AudioOutputBlock& part, double pace) noexcept;
    // Mixes what the old place still gives into the part.
    void Fade(const AudioOutputBlock& part, double pace) noexcept;

    MixerResampleKernel kernel_;
    // Frames of the source, interleaved: the ones the kernel still reaches back to, then the ones read ahead.
    std::vector<float> window_;
    std::uint32_t blockFrames_{};
    std::size_t frames_{};
    // Where the next frame given is read, in frames from the window's start.
    double position_{};
    std::int32_t longestSlip_{};
    // Frames before the kernel's reach that are kept, so the place can move back.
    std::size_t kept_{};
    // The fade from the old place: how far the old place is from the new one, and the frames it lasts and has left.
    std::int32_t fadeFrom_{};
    std::uint32_t fadeFrames_{1};
    std::uint32_t fadeLeft_{};
};
} // namespace PhantomAudio
