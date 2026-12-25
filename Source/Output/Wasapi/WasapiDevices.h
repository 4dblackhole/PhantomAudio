#pragma once

// Audio feature: the playback devices of Windows, for every output that opens them through WASAPI.

#include "Output/AudioOutput.h"

#include <Windows.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <optional>
#include <string>
#include <variant>
#include <vector>


namespace PhantomAudio
{
class DeviceNotifications;

// A device ready to be opened.
struct WasapiDevice
{
    // Windows shares its device objects by reference count.
    Microsoft::WRL::ComPtr<IMMDevice> device;
    // Its place in the list List gave last.
    int index{};
};

// The program's thread only, which must have entered a COM apartment.
class WasapiDevices final
{
public:
    WasapiDevices();
    ~WasapiDevices();
    WasapiDevices(const WasapiDevices&) = delete;
    WasapiDevices& operator=(const WasapiDevices&) = delete;

    // The devices in use now, the system's default first and the others in Windows' order. The indices stay valid
    // until the next List.
    [[nodiscard]] std::variant<std::vector<AudioDeviceInfo>, std::string> List();
    // The device at an index of the last list, or the system's default device now when there is no index.
    [[nodiscard]] std::variant<WasapiDevice, std::string> Find(std::optional<int> index);
    // Whether the devices are no longer the ones List gave last. Windows' notifications say when to look, so a call
    // with nothing new costs one atomic read.
    [[nodiscard]] bool TakeChanged();

private:
    struct Entry
    {
        // Windows' name for the endpoint, which stays the same across lists.
        std::wstring id;
        AudioDeviceInfo info;
        [[nodiscard]] bool operator==(const Entry& other) const;
    };

    // Asks Windows for the device enumerator and its notifications, once.
    [[nodiscard]] std::optional<std::string> Connect();
    [[nodiscard]] std::variant<std::vector<Entry>, std::string> Enumerate();

    // Windows shares the enumerator by reference count.
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator_;
    // Shared with Windows, which calls it from its own threads until it is unregistered.
    Microsoft::WRL::ComPtr<DeviceNotifications> notifications_;
    // What List gave last; empty before the first.
    std::optional<std::vector<Entry>> listed_;
};

} // namespace PhantomAudio
