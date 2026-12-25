# 공개 헤더 include/PhantomAudio.h 하나가 이 라이브러리의 전부인지 봅니다. 컴파일은 CPU 시험의 PublicHeaderTests.cpp가 봅니다.
#   1. include 폴더에는 이 헤더만 있습니다.
#   2. 헤더가 include하는 것은 C++ 표준 라이브러리뿐입니다(<cstdint>처럼 .h가 없는 이름).
#   3. 표준 라이브러리의 소유 타입이 경계를 넘지 않습니다. 배치가 컴파일 옵션(Debug와 Release)에 따라 달라집니다.
#   4. 묶음(package/include)이 있으면 같은 내용입니다.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$header = Join-Path $root 'include\PhantomAudio.h'
$packaged = Join-Path $root 'package\include\PhantomAudio.h'
$problems = @()

$files = @(Get-ChildItem -LiteralPath (Join-Path $root 'include') -Recurse -File)
if (($files.Count -ne 1) -or ($files[0].FullName -ne $header)) { $problems += "include must hold PhantomAudio.h alone: $($files.Name -join ', ')" }

$number = 0
foreach ($line in [IO.File]::ReadAllLines($header)) {
    ++$number
    $code = $line -replace '//.*$', ''
    if (($code -match '^\s*#\s*include') -and ($code -notmatch '^\s*#\s*include\s*<[a-z_]+>\s*$')) { $problems += "PhantomAudio.h($number): includes more than the standard library: $($line.Trim())" }
    if ($code -match '\bstd::(string|wstring|vector|function|unique_ptr|shared_ptr|variant|map|unordered_map|deque|list)\b') { $problems += "PhantomAudio.h($number): std::$($Matches[1]) must not cross the library's border" }
}
if ((Test-Path -LiteralPath $packaged) -and ([IO.File]::ReadAllText($packaged).Replace("`r`n", "`n") -cne [IO.File]::ReadAllText($header).Replace("`r`n", "`n"))) { $problems += 'package/include/PhantomAudio.h is not include/PhantomAudio.h; build the solution' }

if ($problems.Count) {
    $problems | ForEach-Object { Write-Output $_ }
    exit 1
}
Write-Output 'include/PhantomAudio.h is self-contained.'
