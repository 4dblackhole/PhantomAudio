param([Parameter(Mandatory = $true)][string]$Root, [double]$Level = 0.1, [int]$OwnerProcessId = 0,
      [Parameter(Mandatory = $true)][string]$Log)
# 검증 스크립트(엔진 VerifyEngine.ps1, Client Test.ps1)가 테스트를 돌리는 동안 따로 띄우는 감시 프로세스입니다.
# 띄운 스크립트가 소유하고, 끝날 때 멈춥니다.
# - 실행 파일이 $Root 아래에 있는 프로세스(그 워크트리의 게임 exe와 테스트 exe)의 오디오 세션마다 그 앱의 볼륨
#   (ISimpleAudioVolume, 볼륨 믹서의 앱별 슬라이더)을 $Level로 맞춥니다. Windows 전체 볼륨과 다른 프로그램은 건드리지 않습니다.
# - 0.1초마다 확인하므로 세션이 생긴 직후 잠깐은 원래 크기로 납니다.
# - 소유자($OwnerProcessId)가 끝나면 스스로 끝납니다. 띄운 스크립트가 강제로 끝나도 감시가 남지 않습니다.
# - 낮춘 세션마다 $Log에 한 줄을 적습니다. 준비가 끝나면 'watching' 줄을 먼저 적습니다(띄운 스크립트가 이 줄을 기다림).
$ErrorActionPreference = 'Stop'
$Root = $Root.TrimEnd('\') + '\'

if (-not ('TestAudioVolumeWatch' -as [type])) {
    # MSBuild·개발자 환경의 LIB에 없는 경로가 섞이면 Add-Type의 C# 컴파일러가 그 경고를 오류로 봅니다.
    # 이 코드는 LIB의 라이브러리를 쓰지 않으므로 컴파일하는 동안만 비웁니다(GenerateAssetPack.ps1과 같은 이유).
    $savedLib = $env:LIB
    $env:LIB = $null
    try {
        Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

// Core Audio의 COM 인터페이스. IID와 메서드 순서는 Windows SDK의 mmdeviceapi.h, audiopolicy.h, audioclient.h와 같습니다.
[ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMMDeviceEnumerator {
    [PreserveSig] int EnumAudioEndpoints(int flow, int state, out IMMDeviceCollection devices);
}

[ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMMDeviceCollection {
    [PreserveSig] int GetCount(out uint count);
    [PreserveSig] int Item(uint index, out IMMDevice device);
}

[ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMMDevice {
    [PreserveSig] int Activate(ref Guid iid, int context, IntPtr parameters, [MarshalAs(UnmanagedType.IUnknown)] out object endpoint);
}

[ComImport, Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioSessionManager2 {
    [PreserveSig] int GetAudioSessionControl(IntPtr sessionGuid, int flags, out IntPtr control);
    [PreserveSig] int GetSimpleAudioVolume(IntPtr sessionGuid, int flags, out IntPtr volume);
    [PreserveSig] int GetSessionEnumerator(out IAudioSessionEnumerator sessions);
}

[ComImport, Guid("E2F5BB11-0570-40CA-ACDD-3AA01277DEE8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioSessionEnumerator {
    [PreserveSig] int GetCount(out int count);
    [PreserveSig] int GetSession(int index, out IAudioSessionControl2 session);
}

[ComImport, Guid("BFB7FF88-7239-4FC9-8FA2-07C950BE9C6D"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioSessionControl2 {
    [PreserveSig] int GetState(out int state);
    [PreserveSig] int GetDisplayName(out IntPtr name);
    [PreserveSig] int SetDisplayName(IntPtr name, IntPtr context);
    [PreserveSig] int GetIconPath(out IntPtr path);
    [PreserveSig] int SetIconPath(IntPtr path, IntPtr context);
    [PreserveSig] int GetGroupingParam(out Guid param);
    [PreserveSig] int SetGroupingParam(IntPtr param, IntPtr context);
    [PreserveSig] int RegisterAudioSessionNotification(IntPtr client);
    [PreserveSig] int UnregisterAudioSessionNotification(IntPtr client);
    [PreserveSig] int GetSessionIdentifier(out IntPtr id);
    [PreserveSig] int GetSessionInstanceIdentifier(out IntPtr id);
    [PreserveSig] int GetProcessId(out uint pid);
}

[ComImport, Guid("87CE5498-68D6-44E5-9215-6DA47EF883D8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ISimpleAudioVolume {
    [PreserveSig] int SetMasterVolume(float level, ref Guid context);
    [PreserveSig] int GetMasterVolume(out float level);
}

[ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")]
class MMDeviceEnumeratorComObject { }

public static class TestAudioVolumeWatch {
    const int RenderFlow = 0, ActiveDevices = 1, InProcServer = 1, QueryLimitedInformation = 0x1000;

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool QueryFullProcessImageName(IntPtr process, uint flags, StringBuilder name, ref uint size);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr handle);

    // 프로세스 실행 파일의 전체 경로. 열 수 없는 프로세스(시스템 소리 세션 등)는 null입니다.
    static string ImagePath(uint pid) {
        IntPtr process = OpenProcess(QueryLimitedInformation, false, pid);
        if (process == IntPtr.Zero) return null;
        try {
            var name = new StringBuilder(1024);
            uint size = (uint)name.Capacity;
            return QueryFullProcessImageName(process, 0, name, ref size) ? name.ToString() : null;
        } finally { CloseHandle(process); }
    }

    // 켜진 모든 출력 장치에서 root 아래 실행 파일의 세션을 level로 맞추고, 바꾼 세션마다 한 줄을 돌려줍니다.
    public static List<string> Apply(string root, float level) {
        var changed = new List<string>();
        var enumerator = (IMMDeviceEnumerator)new MMDeviceEnumeratorComObject();
        IMMDeviceCollection devices;
        if (enumerator.EnumAudioEndpoints(RenderFlow, ActiveDevices, out devices) != 0) return changed;
        uint deviceCount;
        devices.GetCount(out deviceCount);
        var managerIid = typeof(IAudioSessionManager2).GUID;
        for (uint d = 0; d < deviceCount; ++d) {
            IMMDevice device;
            if (devices.Item(d, out device) != 0) continue;
            object manager;
            if (device.Activate(ref managerIid, InProcServer, IntPtr.Zero, out manager) != 0) continue;
            IAudioSessionEnumerator sessions;
            if (((IAudioSessionManager2)manager).GetSessionEnumerator(out sessions) != 0) continue;
            int count;
            sessions.GetCount(out count);
            for (int i = 0; i < count; ++i) {
                IAudioSessionControl2 session;
                if (sessions.GetSession(i, out session) != 0) continue;
                uint pid;
                if (session.GetProcessId(out pid) != 0 || pid == 0) continue;
                string path = ImagePath(pid);
                if (path == null || !path.StartsWith(root, StringComparison.OrdinalIgnoreCase)) continue;
                var volume = (ISimpleAudioVolume)session;
                float current;
                if (volume.GetMasterVolume(out current) != 0 || Math.Abs(current - level) < 0.001f) continue;
                var context = Guid.Empty;
                if (volume.SetMasterVolume(level, ref context) != 0) continue;
                changed.Add(string.Format("{0:0.##} -> {1:0.##}, pid {2}, {3}", current, level, pid, path));
            }
        }
        return changed;
    }
}
'@
    }
    finally {
        $env:LIB = $savedLib
    }
}

function Write-WatchLine([string]$Text) {
    "[$(Get-Date -Format 'HH:mm:ss.fff')] $Text" | Out-File -LiteralPath $Log -Append -Encoding utf8
}

# 소유자를 기다리는 시간이 곧 확인 간격입니다. 소유자를 주지 않으면(직접 실행) 멈출 때까지 돕니다.
$owner = if ($OwnerProcessId -gt 0) { [Diagnostics.Process]::GetProcessById($OwnerProcessId) } else { $null }
Write-WatchLine "watching $Root at $Level"
$lastError = ''
while ($true) {
    try {
        foreach ($line in [TestAudioVolumeWatch]::Apply($Root, [float]$Level)) { Write-WatchLine $line }
        $lastError = ''
    }
    catch {
        # 같은 오류를 0.1초마다 되풀이해 적지 않습니다.
        if ($_.Exception.Message -ne $lastError) { Write-WatchLine "error: $($_.Exception.Message)" }
        $lastError = $_.Exception.Message
    }
    if ($null -eq $owner) { Start-Sleep -Milliseconds 100; continue }
    if ($owner.WaitForExit(100)) { break }
}
