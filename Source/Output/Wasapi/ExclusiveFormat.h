#pragma once

// Audio feature: the formats a WASAPI exclusive stream asks its device for, in the order it asks. Pure data, tested
// without a device.
//
// Shared mode plays in one format, the audio engine's. A device held exclusively is fed in a format of its own, and
// Windows names none that is near: each one is asked for in turn (IAudioClient::IsFormatSupported).

#include "Output/Wasapi/DeviceSampleWriter.h"

#include <cstdint>
#include <vector>


namespace PhantomAudio
{
struct ExclusiveFormat
{
    int sampleRate{};
    // How one sample is stored and how many channels a frame has.
    DeviceSampleFormat samples;
    // The bits of a stored sample that count: all of them, or the upper 24 of an Int32's 32.
    std::uint32_t validBits{};

    [[nodiscard]] bool operator==(const ExclusiveFormat& other) const noexcept
    {
        const bool samplesAlike = samples.encoding == other.samples.encoding && samples.channels == other.samples.channels;
        return samplesAlike && sampleRate == other.sampleRate && validBits == other.validBits;
    }
};

// Bits one stored sample takes.
[[nodiscard]] std::uint32_t ContainerBits(DeviceSampleEncoding encoding) noexcept;

// The formats to ask for at `sampleRate`, best first. The rate is not negotiable: an exclusive stream is not
// converted, so a device that takes none of them at this rate cannot be held at it.
// - Samples: float, then integers from the widest to 16 bits. More bits lose less of the mix.
// - Channels: as many as the device has (the mix goes to its first two), then two for a device that has more or
//   fewer and takes stereo.
[[nodiscard]] std::vector<ExclusiveFormat> ExclusiveFormatCandidates(int sampleRate, std::uint32_t deviceChannels);

} // namespace PhantomAudio
