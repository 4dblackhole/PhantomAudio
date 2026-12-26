#include "Output/Wasapi/ExclusiveFormat.h"

#include <array>


namespace PhantomAudio
{
namespace
{
    constexpr std::uint32_t StereoChannels = 2;

    struct StoredSample
    {
        DeviceSampleEncoding encoding;
        std::uint32_t validBits;
    };
    // Best first. An Int32 of 24 valid bits is what many USB interfaces take: 24 bits in a 32-bit slot.
    constexpr std::array StoredSamples{
        StoredSample{DeviceSampleEncoding::Float32, 32}, StoredSample{DeviceSampleEncoding::Int32, 32},
        StoredSample{DeviceSampleEncoding::Int32, 24},   StoredSample{DeviceSampleEncoding::Int24, 24},
        StoredSample{DeviceSampleEncoding::Int16, 16},
    };
}

std::uint32_t ContainerBits(const DeviceSampleEncoding encoding) noexcept
{
    constexpr std::uint32_t Bits16 = 16, Bits24 = 24, Bits32 = 32;
    if (encoding == DeviceSampleEncoding::Int16)
        return Bits16;
    return encoding == DeviceSampleEncoding::Int24 ? Bits24 : Bits32;
}

std::vector<ExclusiveFormat> ExclusiveFormatCandidates(const int sampleRate, const std::uint32_t deviceChannels)
{
    std::vector<ExclusiveFormat> candidates;
    for (const StoredSample& stored : StoredSamples)
    {
        if (deviceChannels != 0)
            candidates.push_back({sampleRate, {stored.encoding, deviceChannels}, stored.validBits});
        if (deviceChannels != StereoChannels)
            candidates.push_back({sampleRate, {stored.encoding, StereoChannels}, stored.validBits});
    }
    return candidates;
}

} // namespace PhantomAudio
