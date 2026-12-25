[CmdletBinding()]
param([ValidateSet('Build', 'Rebuild')][string]$Target = 'Rebuild', [switch]$SkipDevice, [switch]$FullCpu)
# 병합 전 검증(Docs/Testing.md). 모든 단계를 돌리고 끝에 결과 표를 적습니다. 하나라도 실패하면 exit 1.
#   1. PhantomAudio.sln Debug·Release·QA 빌드 + MSVC Code Analysis(기본 Rebuild). 경고도 실패
#   2. 공개 헤더(CheckPublicHeader.ps1), 구성마다 묶음에 lib와 pdb가 있는지
#   3. CPU 시험 Debug·Release·QA
#   4. 장치 시험: 구성마다 실행 파일이 알려 주는 목록(--list)을 하나씩 별도 프로세스로
#   5. 스타일 검사(self-test, 전체)
# 처음부터 끝까지 공유 Engine 잠금(VerifyLock.ps1, PhantomCore·Client 검증과 같은 잠금)을 쥐고, 이 저장소 아래 exe의
# 앱 볼륨을 10%로 줄입니다(TestAudioVolume.ps1, Windows 전체 볼륨은 그대로).
# - CPU: 이 프로세스와 자식을 논리 코어 절반(affinity 0x43FC)·BelowNormal로 돌리고 cl /MP4, msbuild /m:4 /nodeReuse:false를 씁니다.
#   -FullCpu는 사용자가 PC를 비워 둔 때만 씁니다(제한 없음).
# - 데모(바탕화면 youmu-demo)나 EternalReturn이 떠 있으면 잠금을 잡기 전과 장치 시험마다 끝날 때까지 기다립니다.
# - 빌드가 손상된 obj·pdb로 실패하면(BuildRetry.ps1) 그 구성의 중간 파일 폴더를 지우고 한 번만 다시 빌드합니다.
# - -SkipDevice는 장치 시험(4)을 건너뜁니다(소리 장치를 쓸 수 없을 때. 병합 전 검증으로는 부족).
# 로그: build/verify/
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$logDir = Join-Path $root 'build\verify'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
Set-Location $root
$configurations = @('Debug', 'Release', 'QA')

if (-not $FullCpu) {
    $self = [Diagnostics.Process]::GetCurrentProcess()
    $self.ProcessorAffinity = [IntPtr]0x43FC
    $self.PriorityClass = 'BelowNormal'
    $env:_CL_ = '/MP4'
}
$env:MSBUILDDISABLENODEREUSE = '1'
$msbuildNodes = if ($FullCpu) { '/m' } else { '/m:4' }

$results = New-Object System.Collections.Generic.List[string]
function Write-Step([string]$Text) { Write-Host "[$(Get-Date -Format HH:mm:ss)] $Text" }
function Add-Result([string]$Name, [bool]$Passed, [string]$Detail = '') {
    $line = "$(if ($Passed) { 'PASS' } else { 'FAIL' }) $Name"
    if ($Detail) { $line += " ($Detail)" }
    $results.Add($line)
    Write-Step $line
}
# 사용자가 데모나 EternalReturn을 하는 동안 소리 시험을 하지 않습니다.
function Wait-UserApps {
    $notice = [datetime]::MinValue
    while (Get-Process -ErrorAction SilentlyContinue | Where-Object { ($_.Path -like '*\Desktop\youmu-demo\*') -or ($_.ProcessName -like 'EternalReturn*') }) {
        if (((Get-Date) - $notice).TotalMinutes -ge 5) { Write-Step 'waiting: the demo or EternalReturn is running'; $notice = Get-Date }
        Start-Sleep -Seconds 30
    }
}

# Visual Studio 개발자 환경
if (-not ((Get-Command cl -ErrorAction SilentlyContinue) -and (Get-Command msbuild -ErrorAction SilentlyContinue))) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $install = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $install) { throw 'C++ 도구가 있는 Visual Studio를 찾지 못했습니다.' }
    $env:Path = "$(Split-Path -Parent $vswhere);$env:Path"
    Import-Module (Join-Path $install 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $install -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
    Set-Location $root
}

$script:RepoRoot = $root
. (Join-Path $PSScriptRoot 'VerifyLock.ps1')
. (Join-Path $PSScriptRoot 'BuildRetry.ps1')

function Invoke-SolutionBuild([string]$Configuration) {
    $log = Join-Path $logDir "build-$Configuration.log"
    $build = { msbuild PhantomAudio.sln $msbuildNodes /nodeReuse:false /nologo /v:m /t:$Target /p:Configuration=$Configuration /p:Platform=x64 /p:RunCodeAnalysis=true *> $log }
    & $build
    if (Test-CorruptIntermediates $log) {
        Write-Step "corrupt intermediates in $Configuration -> removing them and retrying once"
        Copy-Item -LiteralPath $log -Destination "$log.first" -Force
        Get-IntermediateDirs -Roots @(Join-Path $root 'build\obj') -Configurations @($Configuration) |
            ForEach-Object { Write-Step "  remove $_"; Remove-Item -LiteralPath $_ -Recurse -Force }
        & $build
    }
    $code = $LASTEXITCODE
    # msbuild가 0을 내도 로그에 오류 줄이 있으면 실패입니다. 분석 경고도 실패로 셉니다.
    $diagnostics = @(Select-String -LiteralPath $log -Pattern ': (fatal )?error [A-Za-z]+\d+|: warning [A-Za-z]+\d+' | Select-Object -First 40)
    $diagnostics | ForEach-Object { Write-Host "  $($_.Line)" }
    Add-Result "build $Configuration" (($code -eq 0) -and ($diagnostics.Count -eq 0)) "log: $log"
    $missing = @('PhantomAudio.lib', 'PhantomAudio.pdb' | Where-Object { -not (Test-Path -LiteralPath (Join-Path $root "package\lib\x64\$Configuration\$_")) })
    Add-Result "package $Configuration" ($missing.Count -eq 0) $(if ($missing.Count) { "missing $($missing -join ', ')" } else { '' })
}

function Invoke-Logged([string]$Name, [string]$Log, [scriptblock]$Command) {
    # 부른 프로그램이 stderr에 쓰면 PowerShell 5.1이 그 줄을 오류 레코드로 만듭니다. 'Stop'이면 스크립트가 거기서 끝나므로
    # 이 함수 안에서만 'Continue'로 두고, 레코드를 글자로 바꿔 로그에 적습니다. 결과는 종료 코드로만 판단합니다.
    $ErrorActionPreference = 'Continue'
    $global:LASTEXITCODE = 0
    & $Command 2>&1 | ForEach-Object { "$_" } | Out-File -LiteralPath $Log
    $code = $LASTEXITCODE
    Add-Result $Name ($code -eq 0) $(if ($code -ne 0) { "exit $code, log: $Log" } else { '' })
}

function Invoke-DeviceTests([string]$Configuration) {
    $exe = Join-Path $root "bin\x64\$Configuration\PhantomAudio.Device.Tests.exe"
    $names = @(if (Test-Path -LiteralPath $exe) { & $exe --list })
    if ($names.Count -eq 0) { Add-Result "device $Configuration" $false "no test list from $exe"; return }
    # Invoke-Logged의 인자 이름($Name, $Log)과 겹치면 블록 안에서 그쪽 값이 보입니다.
    foreach ($test in $names) {
        Wait-UserApps
        Invoke-Logged "device $Configuration $test" (Join-Path $logDir "device-$Configuration-$test.log") { & $exe $test }
    }
}

function Start-TestAudioVolume {
    $log = Join-Path $logDir 'test-audio-volume.log'
    Remove-Item -LiteralPath $log -Force -ErrorAction SilentlyContinue
    $arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$(Join-Path $PSScriptRoot 'TestAudioVolume.ps1')`"",
        '-Root', "`"$root`"", '-Level', '0.1', '-OwnerProcessId', $PID, '-Log', "`"$log`"")
    $watch = Start-Process -FilePath powershell -ArgumentList $arguments -WindowStyle Hidden -PassThru
    $deadline = (Get-Date).AddSeconds(20)
    while ((Get-Date) -lt $deadline -and -not $watch.HasExited) {
        if ((Test-Path -LiteralPath $log) -and (Select-String -LiteralPath $log -Pattern 'watching' -Quiet)) { break }
        Start-Sleep -Milliseconds 100
    }
    if ($watch.HasExited) { throw "시험 음량 감시가 시작하자마자 끝났습니다(log: $log)." }
    Write-Step "test app volume: 10% while testing (log: $log)"
    return $watch
}

Wait-UserApps
Write-Step 'waiting for the shared Engine lock'
$lock = $null
$audioWatch = $null
try {
    $lock = Enter-VerifyLock -Kind Engine -Owner ((Get-VerifyOwner) + '-audio')
    Write-Step "lock: $lock"
    $audioWatch = Start-TestAudioVolume

    foreach ($configuration in $configurations) { Invoke-SolutionBuild $configuration }
    Invoke-Logged 'public header' (Join-Path $logDir 'public-header.log') { & (Join-Path $PSScriptRoot 'CheckPublicHeader.ps1') }
    foreach ($configuration in $configurations) {
        $exe = Join-Path $root "bin\x64\$configuration\PhantomAudio.Cpu.Tests.exe"
        if (-not (Test-Path -LiteralPath $exe)) { Add-Result "cpu tests $configuration" $false "missing $exe"; continue }
        Invoke-Logged "cpu tests $configuration" (Join-Path $logDir "cpu-$configuration.log") { & $exe }
    }
    if (-not $SkipDevice) { foreach ($configuration in $configurations) { Invoke-DeviceTests $configuration } }
    Invoke-Logged 'style self-test' (Join-Path $logDir 'style-self-test.log') { python (Join-Path $PSScriptRoot 'check_style.py') --self-test }
    Invoke-Logged 'style' (Join-Path $logDir 'style.log') { python (Join-Path $PSScriptRoot 'check_style.py') }
}
finally {
    if ($null -ne $audioWatch -and -not $audioWatch.HasExited) { Stop-Process -Id $audioWatch.Id -Force -ErrorAction SilentlyContinue }
    if ($null -ne $lock) { Exit-VerifyLock $lock; Write-Step 'released the Engine lock' }
}

$failed = @($results | Where-Object { $_ -like 'FAIL*' })
$summary = Join-Path $logDir 'summary.txt'
$results | Set-Content -Encoding utf8 $summary
Write-Host ''
Write-Host "SUMMARY: $($results.Count - $failed.Count)/$($results.Count) passed (summary: $summary)"
$failed | ForEach-Object { Write-Host $_ }
if ($failed.Count) { exit 1 }
'AUDIO VERIFY PASSED'
