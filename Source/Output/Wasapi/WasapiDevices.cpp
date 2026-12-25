// initguid.h has this file define the property keys it uses: it comes before the headers that declare them, and after
// COM's own, which do not compile behind it.
#include <objbase.h>
#include <initguid.h>

#include "Output/Wasapi/WasapiDevices.h"
#include "Output/Wasapi/WasapiError.h"

#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propidl.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <utility>

#pragma comment(lib, "ole32.lib")

namespace PhantomAudio
{
// Remembers that Windows said something about its devices. It is called on Windows' threads.
class DeviceNotifications final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                          IMMNotificationClient>
{
public:
    [[nodiscard]] bool Take() noexcept { return changed_.exchange(false, std::memory_order_acquire); }

    IFACEMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return Changed(); }
    IFACEMETHODIMP OnDeviceAdded(LPCWSTR) override { return Changed(); }
    IFACEMETHODIMP OnDeviceRemoved(LPCWSTR) override { return Changed(); }
    IFACEMETHODIMP OnDefaultDeviceChanged(const EDataFlow flow, const ERole role, LPCWSTR) override
    {
        return flow == eRender && role == eConsole ? Changed() : S_OK;
    }
    IFACEMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override
    {
        const bool listed = IsEqualPropertyKey(key, PKEY_Device_FriendlyName) ||
                            IsEqualPropertyKey(key, PKEY_AudioEngine_DeviceFormat);
        return listed ? Changed() : S_OK;
    }

private:
    HRESULT Changed() noexcept
    {
        changed_.store(true, std::memory_order_release);
        return S_OK;
    }
    std::atomic<bool> changed_{};
};

namespace
{
    using Microsoft::WRL::ComPtr;

    // A value read from a device's property store.
    class DeviceProperty
    {
    public:
        DeviceProperty(IPropertyStore& store, const PROPERTYKEY& key) noexcept
        {
            PropVariantInit(&value_);
            static_cast<void>(store.GetValue(key, &value_));
        }
        ~DeviceProperty() { static_cast<void>(PropVariantClear(&value_)); }
        DeviceProperty(const DeviceProperty&) = delete;
        DeviceProperty& operator=(const DeviceProperty&) = delete;

        // Empty when the device has no such text.
        [[nodiscard]] std::string Text() const
        {
            if (value_.vt != VT_LPWSTR || value_.pwszVal == nullptr)
                return {};
            const std::wstring_view wide = value_.pwszVal;
            const int length = static_cast<int>(wide.size());
            std::string text(static_cast<std::size_t>(
                                 WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr)),
                             '\0');
            static_cast<void>(WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, text.data(),
                                                  static_cast<int>(text.size()), nullptr, nullptr));
            return text;
        }
        // Null when the device has no such format.
        [[nodiscard]] const WAVEFORMATEX* Format() const noexcept
        {
            if (value_.vt != VT_BLOB || value_.blob.cbSize < sizeof(WAVEFORMATEX))
                return nullptr;
            return reinterpret_cast<const WAVEFORMATEX*>(value_.blob.pBlobData);
        }

    private:
        PROPVARIANT value_{};
    };

    [[nodiscard]] std::variant<std::wstring, HRESULT> EndpointId(IMMDevice& device)
    {
        LPWSTR text{};
        if (const HRESULT result = device.GetId(&text); FAILED(result))
            return result;
        std::wstring id = text;
        CoTaskMemFree(text);
        return id;
    }

    // What a list says about a device; the parts Windows does not know stay empty.
    [[nodiscard]] AudioDeviceInfo Describe(IMMDevice& device)
    {
        AudioDeviceInfo info{.backend = AudioOutputBackend::Wasapi};
        ComPtr<IPropertyStore> store;
        if (FAILED(device.OpenPropertyStore(STGM_READ, &store)))
            return info;
        info.name = DeviceProperty(*store.Get(), PKEY_Device_FriendlyName).Text();
        const DeviceProperty format(*store.Get(), PKEY_AudioEngine_DeviceFormat);
        if (const WAVEFORMATEX* const shared = format.Format())
        {
            info.sampleRate = static_cast<int>(shared->nSamplesPerSec);
            info.speakerChannels = shared->nChannels;
        }
        return info;
    }
}

bool WasapiDevices::Entry::operator==(const Entry& other) const
{
    const bool sameFormat =
        info.sampleRate == other.info.sampleRate && info.speakerChannels == other.info.speakerChannels;
    return sameFormat && id == other.id && info.name == other.info.name;
}

WasapiDevices::WasapiDevices() = default;

WasapiDevices::~WasapiDevices()
{
    if (notifications_)
        static_cast<void>(enumerator_->UnregisterEndpointNotificationCallback(notifications_.Get()));
}

std::optional<std::string> WasapiDevices::Connect()
{
    if (enumerator_)
        return std::nullopt;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (const HRESULT result =
            CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        FAILED(result))
        return WasapiFailure("list the audio devices", result);
    auto notifications = Microsoft::WRL::Make<DeviceNotifications>();
    const HRESULT registered =
        notifications ? enumerator->RegisterEndpointNotificationCallback(notifications.Get()) : E_OUTOFMEMORY;
    if (FAILED(registered))
        return WasapiFailure("watch the audio devices", registered);
    enumerator_ = std::move(enumerator);
    notifications_ = std::move(notifications);
    return std::nullopt;
}

std::variant<std::vector<WasapiDevices::Entry>, std::string> WasapiDevices::Enumerate()
{
    if (auto failed = Connect())
        return std::move(*failed);
    ComPtr<IMMDeviceCollection> endpoints;
    if (const HRESULT result = enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &endpoints); FAILED(result))
        return WasapiFailure("list the audio devices", result);
    UINT count{};
    if (const HRESULT result = endpoints->GetCount(&count); FAILED(result))
        return WasapiFailure("count the audio devices", result);

    std::vector<Entry> entries;
    entries.reserve(count);
    for (UINT index = 0; index < count; ++index)
    {
        // A device that goes away while the list is read is left out; its notification has the list read again.
        ComPtr<IMMDevice> device;
        if (FAILED(endpoints->Item(index, &device)))
            continue;
        auto id = EndpointId(*device.Get());
        if (auto* const text = std::get_if<std::wstring>(&id))
            entries.push_back({std::move(*text), Describe(*device.Get())});
    }

    // No default device leaves Windows' order.
    ComPtr<IMMDevice> standard;
    if (SUCCEEDED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &standard)))
    {
        const auto id = EndpointId(*standard.Get());
        const auto* const text = std::get_if<std::wstring>(&id);
        const auto found = text ? std::ranges::find(entries, *text, &Entry::id) : entries.end();
        if (found != entries.end())
            std::rotate(entries.begin(), found, found + 1);
    }
    for (std::size_t index = 0; index < entries.size(); ++index)
        entries[index].info.driverIndex = static_cast<int>(index);
    return entries;
}

std::variant<std::vector<AudioDeviceInfo>, std::string> WasapiDevices::List()
{
    auto entries = Enumerate();
    if (auto* const failed = std::get_if<std::string>(&entries))
        return std::move(*failed);
    listed_ = std::move(std::get<std::vector<Entry>>(entries));
    std::vector<AudioDeviceInfo> devices;
    devices.reserve(listed_->size());
    for (const Entry& entry : *listed_)
        devices.push_back(entry.info);
    return devices;
}

std::variant<WasapiDevice, std::string> WasapiDevices::Find(const std::optional<int> index)
{
    if (auto failed = Connect())
        return std::move(*failed);
    WasapiDevice found;
    if (index)
    {
        const bool inList = listed_ && *index >= 0 && static_cast<std::size_t>(*index) < listed_->size();
        if (!inList)
            return "There is no audio device " + std::to_string(*index) + " in the list.";
        const std::wstring& id = (*listed_)[static_cast<std::size_t>(*index)].id;
        if (const HRESULT result = enumerator_->GetDevice(id.c_str(), &found.device); FAILED(result))
            return WasapiFailure("find the audio device", result);
        found.index = *index;
        return found;
    }

    if (const HRESULT result = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &found.device); FAILED(result))
        return WasapiFailure("find the default audio device", result);
    const auto id = EndpointId(*found.device.Get());
    if (const auto* const failed = std::get_if<HRESULT>(&id))
        return WasapiFailure("find the default audio device", *failed);
    // Someone who has not asked for the list yet, or has an old one, gets the index the next list will show.
    auto entries = Enumerate();
    if (auto* const failed = std::get_if<std::string>(&entries))
        return std::move(*failed);
    const auto& current = std::get<std::vector<Entry>>(entries);
    const auto entry = std::ranges::find(current, std::get<std::wstring>(id), &Entry::id);
    if (entry == current.end())
        return "The default audio device went away while it was opened.";
    found.index = entry->info.driverIndex;
    return found;
}

bool WasapiDevices::TakeChanged()
{
    if (!notifications_ || !notifications_->Take())
        return false;
    // One plugged device sends several notifications, and recording devices send them too.
    const auto entries = Enumerate();
    const auto* const current = std::get_if<std::vector<Entry>>(&entries);
    return listed_ && current && *current != *listed_;
}

} // namespace PhantomAudio
