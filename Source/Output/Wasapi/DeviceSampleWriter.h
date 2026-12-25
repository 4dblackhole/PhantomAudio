#pragma once

// Audio feature: fits the mixer's stereo float frames to what a device takes. Pure arithmetic, tested without a device.

#include <cstddef>
#include <cstdint>
#include <span>


namespace PhantomAudio
{
// How a device stores one sample. All are little endian; integers are signed and full scale is their largest value.
enum class DeviceSampleEncoding
{
    Float32,
    Int16,
    // Three bytes.
    Int24,
    // Also 24 valid bits in a 32-bit container: they are its upper bits, and the device ignores the rest.
    Int32,
};

// One interleaved stream format of a device.
struct DeviceSampleFormat
{
    DeviceSampleEncoding encoding{DeviceSampleEncoding::Float32};
    std::uint32_t channels{};
};

// Writes stereo frames in one device format: left and right to the first two channels (Windows orders channels by
// speaker, front left and front right first), silence to every other channel, and their mean to a device with one
// channel. Integer samples round to the nearest value and stop at full scale; float samples go out as they are.
class DeviceSampleWriter final
{
public:
    explicit DeviceSampleWriter(const DeviceSampleFormat& format) noexcept;

    // Bytes of one frame of the device.
    [[nodiscard]] std::size_t FrameBytes() const noexcept { return frameBytes_; }
    // `stereo` holds interleaved left and right; `device` has room for as many frames.
    void Write(std::span<const float> stereo, std::span<std::byte> device) const noexcept;

private:
    using WriteFrames = void (*)(std::span<const float> stereo, std::span<std::byte> device,
                                 std::size_t frameBytes) noexcept;

    std::size_t frameBytes_{};
    WriteFrames write_{};
};

} // namespace PhantomAudio
