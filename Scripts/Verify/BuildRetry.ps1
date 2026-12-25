# 손상된 중간 파일로 실패한 빌드를 한 번 다시 시도하기 위한 도우미. 엔진 VerifyEngine.ps1과 Client Build.ps1이 dot-source 합니다.
# 중간에 멈춘 빌드는 깨진 obj·pdb를 남기고, 다음 빌드는 그 파일을 최신으로 보아 링크에서 실패합니다
# (LNK1103·LNK4209 디버그 정보 손상: 경고를 오류로 보므로 LNK4209는 LNK1218로 끝남, LNK1236).
# 그 구성의 중간 파일 폴더를 지우면 다시 컴파일됩니다.

# 로그에 손상된 obj·pdb 링크 오류가 있으면 참입니다.
function Test-CorruptIntermediates([string]$Log) {
    return [bool](Select-String -LiteralPath $Log -Pattern 'fatal error LNK(1103|1236)|warning LNK4209' -Quiet)
}

# 솔루션 구성 하나가 빌드하는 프로젝트 구성들(자기 자신과 .sln이 이어 준 구성, 예: QA -> QA, Release).
function Get-SolutionProjectConfigurations([string]$Solution, [string]$Configuration) {
    $pattern = '\.' + [regex]::Escape($Configuration) + '\|x64\.Build\.0 = ([^|]+)\|'
    $mapped = @(Select-String -LiteralPath $Solution -Pattern $pattern | ForEach-Object { $_.Matches[0].Groups[1].Value })
    return @(@($Configuration) + $mapped | Sort-Object -Unique)
}

# 중간 파일 루트마다 <프로젝트>\x64\<구성> 폴더를 찾습니다. $Exclude에 든 프로젝트 이름(예: 분석 전용 폴더)은 뺍니다.
function Get-IntermediateDirs([string[]]$Roots, [string[]]$Configurations, [string[]]$Exclude = @()) {
    foreach ($intermediateRoot in $Roots) {
        if (-not (Test-Path -LiteralPath $intermediateRoot)) { continue }
        foreach ($project in Get-ChildItem -LiteralPath $intermediateRoot -Directory) {
            if ($Exclude -contains $project.Name) { continue }
            foreach ($configuration in $Configurations) {
                $dir = Join-Path $project.FullName "x64\$configuration"
                if (Test-Path -LiteralPath $dir) { $dir }
            }
        }
    }
}
