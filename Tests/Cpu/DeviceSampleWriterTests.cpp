#include "DeviceSampleWriterTests.h"
#include "Output/AudioOutput.h"
#include "Output/Wasapi/DeviceSampleWriter.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <span>
#include <string_view>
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

    // The device bytes of `stereo`, over memory that was not silent before.
    std::vector<std::byte> Written(const DeviceSampleFormat& format, const std::vector<float>& stereo)
    {
        const DeviceSampleWriter writer(format);
        std::vector<std::byte> device(stereo.size() / AudioOutputChannels * writer.FrameBytes(), std::byte{0xCD});
        writer.Write(stereo, device);
        return device;
    }

    float FloatAt(const std::span<const std::byte> bytes, const std::size_t sample)
    {
        float value{};
        std::memcpy(&value, bytes.data() + sample * sizeof(value), sizeof(value));
        return value;
    }

    // A little-endian signed integer of `width` bytes.
    std::int32_t IntegerAt(const std::span<const std::byte> bytes, const std::size_t sample, const std::size_t width)
    {
        std::uint32_t value{};
        std::memcpy(&value, bytes.data() + sample * width, width);
        const auto unusedBits = static_cast<int>((sizeof(value) - width) * 8);
        return static_cast<std::int32_t>(value << unusedBits) >> unusedBits;
    }

    void TestFloatChannels()
    {
        const std::vector<float> stereo{0.25F, -0.5F, 1.5F, -2.0F};
        const auto two = Written({DeviceSampleEncoding::Float32, 2}, stereo);
        bool same = two.size() == stereo.size() * sizeof(float);
        for (std::size_t sample = 0; same && sample < stereo.size(); ++sample)
            same = FloatAt(two, sample) == stereo[sample];
        Check(same, "a stereo float device takes the samples as they are, beyond full scale too");

        const auto six = Written({DeviceSampleEncoding::Float32, 6}, stereo);
        Check(FloatAt(six, 0) == 0.25F && FloatAt(six, 1) == -0.5F, "six channels: left and right go to the front pair");
        Check(FloatAt(six, 6) == 1.5F && FloatAt(six, 7) == -2.0F, "six channels: the second frame starts six on");
        bool silent = true;
        for (const std::size_t channel : {2U, 3U, 4U, 5U, 8U, 9U, 10U, 11U})
            silent = silent && FloatAt(six, channel) == 0.0F;
        Check(silent, "six channels: the others are silent");

        const auto one = Written({DeviceSampleEncoding::Float32, 1}, stereo);
        Check(one.size() == 2 * sizeof(float), "one channel: one sample a frame");
        Check(FloatAt(one, 0) == -0.125F && FloatAt(one, 1) == -0.25F, "one channel: the mean of left and right");
    }

    struct IntegerCase
    {
        std::string_view name;
        DeviceSampleEncoding encoding;
        std::size_t width;
        std::int32_t largest;
        std::int32_t smallest;
        std::int32_t half;
    };

    void TestInteger(const IntegerCase& tested)
    {
        constexpr float NotANumber = std::numeric_limits<float>::quiet_NaN();
        const std::vector<float> stereo{0.5F, -0.5F, 1.0F, -1.0F, 7.0F, -7.0F, 0.0F, NotANumber};
        const auto device = Written({tested.encoding, 2}, stereo);
        const std::vector<std::int32_t> expected{tested.half,    -tested.half,    tested.largest, tested.smallest,
                                                 tested.largest, tested.smallest, 0,              0};
        Check(device.size() == stereo.size() * tested.width, tested.name);
        for (std::size_t sample = 0; sample < expected.size(); ++sample)
            Check(IntegerAt(device, sample, tested.width) == expected[sample], tested.name);

        const auto four = Written({tested.encoding, 4}, {0.5F, -0.5F});
        Check(IntegerAt(four, 2, tested.width) == 0 && IntegerAt(four, 3, tested.width) == 0, tested.name);
        const auto one = Written({tested.encoding, 1}, {1.0F, 0.0F});
        Check(IntegerAt(one, 0, tested.width) == tested.half, tested.name);
    }
}

int TestDeviceSampleWriter()
{
    failureCount = 0;
    TestFloatChannels();
    TestInteger({"16-bit samples", DeviceSampleEncoding::Int16, 2, 32767, -32768, 16384});
    TestInteger({"24-bit samples", DeviceSampleEncoding::Int24, 3, 8388607, -8388608, 4194304});
    TestInteger({"32-bit samples", DeviceSampleEncoding::Int32, 4, 2147483647, -2147483647 - 1, 1073741824});
    const auto rounded = Written({DeviceSampleEncoding::Int16, 2}, {1.4F / 32768.0F, 1.6F / 32768.0F});
    Check(IntegerAt(rounded, 0, 2) == 1 && IntegerAt(rounded, 1, 2) == 2, "samples round to the nearest value");
    if (failureCount == 0)
        std::cout << "Device sample formats: passed.\n";
    return failureCount == 0 ? 0 : 1;
}
