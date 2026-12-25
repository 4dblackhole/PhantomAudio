#include "Support/ComApartment.h"
#include "TestTable.h"

#include <mmdeviceapi.h>
#include <objbase.h>
#include <wrl/client.h>

// What every other test here needs: COM and a default playback device. Nothing is played.
int TestDefaultDevice()
{
    using Microsoft::WRL::ComPtr;
    Checks check;
    const PhantomAudio::ComApartment apartment(COINIT_MULTITHREADED);
    check(SUCCEEDED(apartment.Result()), "the test thread enters COM");
    ComPtr<IMMDeviceEnumerator> devices;
    check(SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))),
          "Windows lists its audio devices");
    ComPtr<IMMDevice> device;
    check(devices && SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device)),
          "this PC has a default playback device");
    return check.Failures();
}
