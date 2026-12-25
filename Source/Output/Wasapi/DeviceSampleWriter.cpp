#include "Output/Wasapi/DeviceSampleWriter.h"
#include "Support/ContractFailure.h"
#include "Output/AudioOutput.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>


namespace PhantomAudio
{
namespace
{
    // `value` times 2^(bits - 1), rounded and kept inside the integer range. Not a number becomes silence.
    template <int Bits>
    [[nodiscard]] std::int32_t ToInteger(const float value) noexcept
    {
        constexpr double Scale = static_cast<double>(std::int64_t{1} << (Bits - 1));
        if (std::isnan(value))
            return 0;
        return static_cast<std::int32_t>(std::clamp(std::nearbyint(value * Scale), -Scale, Scale - 1.0));
    }

    struct Float32Encoding
    {
        static constexpr std::size_t Bytes = 4;
        static void Write(std::byte* const target, const float value) noexcept { std::memcpy(target, &value, Bytes); }
    };
    // The low bytes of a little-endian integer.
    template <int Bits>
    struct IntegerEncoding
    {
        static constexpr std::size_t Bytes = Bits / 8;
        static void Write(std::byte* const target, const float value) noexcept
        {
            const std::int32_t sample = ToInteger<Bits>(value);
            std::memcpy(target, &sample, Bytes);
        }
    };

    template <class Encoding>
    void WriteStereo(const std::span<const float> stereo, const std::span<std::byte> device,
                     const std::size_t frameBytes) noexcept
    {
        // Zero bytes are silence in every encoding.
        std::ranges::fill(device, std::byte{});
        std::byte* frame = device.data();
        for (std::size_t sample = 0; sample < stereo.size(); sample += AudioOutputChannels)
        {
            Encoding::Write(frame, stereo[sample]);
            Encoding::Write(frame + Encoding::Bytes, stereo[sample + 1]);
            frame += frameBytes;
        }
    }

    template <class Encoding>
    void WriteMono(const std::span<const float> stereo, const std::span<std::byte> device,
                   const std::size_t frameBytes) noexcept
    {
        std::byte* frame = device.data();
        for (std::size_t sample = 0; sample < stereo.size(); sample += AudioOutputChannels)
        {
            Encoding::Write(frame, (stereo[sample] + stereo[sample + 1]) * 0.5F);
            frame += frameBytes;
        }
    }
}

DeviceSampleWriter::DeviceSampleWriter(const DeviceSampleFormat& format) noexcept
{
    struct EncodingRow
    {
        std::size_t bytes;
        WriteFrames mono;
        WriteFrames stereo;
    };
    // In the order of DeviceSampleEncoding.
    static constexpr std::array<EncodingRow, 4> Encodings{{
        {Float32Encoding::Bytes, &WriteMono<Float32Encoding>, &WriteStereo<Float32Encoding>},
        {IntegerEncoding<16>::Bytes, &WriteMono<IntegerEncoding<16>>, &WriteStereo<IntegerEncoding<16>>},
        {IntegerEncoding<24>::Bytes, &WriteMono<IntegerEncoding<24>>, &WriteStereo<IntegerEncoding<24>>},
        {IntegerEncoding<32>::Bytes, &WriteMono<IntegerEncoding<32>>, &WriteStereo<IntegerEncoding<32>>},
    }};
    if (format.channels == 0)
        FailContract("A device sample format needs at least one channel.");
    const EncodingRow& encoding = Encodings[static_cast<std::size_t>(format.encoding)];
    frameBytes_ = encoding.bytes * format.channels;
    write_ = format.channels == 1 ? encoding.mono : encoding.stereo;
}

void DeviceSampleWriter::Write(const std::span<const float> stereo, const std::span<std::byte> device) const noexcept
{
    if (device.size() != stereo.size() / AudioOutputChannels * frameBytes_)
        FailContract("The device buffer does not hold as many frames as the mix.");
    write_(stereo, device, frameBytes_);
}

} // namespace PhantomAudio
