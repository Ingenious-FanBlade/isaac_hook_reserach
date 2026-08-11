param(
    [Parameter(Mandatory = $true)]
    [string]$BaselinePath
)

$ErrorActionPreference = 'Stop'
$scriptRoot = [System.IO.Path]::GetFullPath($PSScriptRoot)
$repository = [System.IO.Path]::GetFullPath((Join-Path $scriptRoot '..'))
$artifactsRoot = [System.IO.Path]::GetFullPath((Join-Path $repository 'artifacts'))
$baselineRoot = [System.IO.Path]::GetFullPath($BaselinePath)
$manifestPath = [System.IO.Path]::GetFullPath((Join-Path $repository 'diagnostics\goodtrip-t0\manifest.json'))
$deployScript = [System.IO.Path]::GetFullPath((Join-Path $scriptRoot 'deploy-goodtrip-t0.ps1'))
$restoreScript = [System.IO.Path]::GetFullPath((Join-Path $scriptRoot 'restore-goodtrip-t0.ps1'))
$testRoot = [System.IO.Path]::GetFullPath((Join-Path $artifactsRoot ('goodtrip-t0-fixture-' + [guid]::NewGuid().ToString('N'))))

function Test-PathInside([string]$Candidate, [string]$Parent) {
    $relative = [System.IO.Path]::GetRelativePath($Parent, $Candidate)
    return $relative -ne '..' -and -not $relative.StartsWith("..$([System.IO.Path]::DirectorySeparatorChar)") -and
        -not [System.IO.Path]::IsPathRooted($relative)
}

function Get-Sha256([string]$Path) {
    return (Get-FileHash -Algorithm SHA256 -LiteralPath $Path -ErrorAction Stop).Hash.ToUpperInvariant()
}

if (-not (Test-PathInside $testRoot $artifactsRoot) -or (Test-Path -LiteralPath $testRoot)) {
    throw "fixture 根目录无效：$testRoot"
}
$baselineItem = Get-Item -LiteralPath $baselineRoot -Force -ErrorAction Stop
if (-not $baselineItem.PSIsContainer -or
    ($baselineItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
    throw "基线不是普通目录：$baselineRoot"
}

$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json -Depth 8
$modRoot = Join-Path $testRoot 'mod'
$backupRoot = Join-Path $testRoot 'backups'

try {
    New-Item -ItemType Directory -Path $modRoot,$backupRoot | Out-Null
    $metadataSource = Join-Path $baselineRoot 'metadata.xml'
    if ((Get-Sha256 $metadataSource) -ne [string]$manifest.mod.metadataSha256) {
        throw 'fixture metadata.xml 与 manifest 基线不符。'
    }
    Copy-Item -LiteralPath $metadataSource -Destination (Join-Path $modRoot 'metadata.xml')
    foreach ($file in $manifest.files) {
        $relative = [string]$file.path
        $source = [System.IO.Path]::GetFullPath((Join-Path $baselineRoot $relative))
        $target = [System.IO.Path]::GetFullPath((Join-Path $modRoot $relative))
        if (-not (Test-PathInside $source $baselineRoot) -or -not (Test-PathInside $target $modRoot)) {
            throw "fixture 路径逃逸：$relative"
        }
        if ($null -eq $file.baseSha256) {
            if (Test-Path -LiteralPath $source) { throw "fixture 应缺少基线文件：$relative" }
            continue
        }
        if ((Get-Sha256 $source) -ne [string]$file.baseSha256) {
            throw "fixture 基线哈希错误：$relative"
        }
        New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force | Out-Null
        Copy-Item -LiteralPath $source -Destination $target
    }

    & $deployScript -ModPath $modRoot -BackupRoot $backupRoot | Out-Null
    $firstBackup = @(Get-ChildItem -LiteralPath $backupRoot -Directory)
    if ($firstBackup.Count -ne 1) { throw '首次部署未产生唯一备份。' }
    & $deployScript -ModPath $modRoot -BackupRoot $backupRoot | Out-Null
    if (@(Get-ChildItem -LiteralPath $backupRoot -Directory).Count -ne 1) {
        throw '幂等部署不应创建新备份。'
    }

    & $restoreScript -ModPath $modRoot -BackupPath $firstBackup[0].FullName | Out-Null
    & $deployScript -ModPath $modRoot -BackupRoot $backupRoot | Out-Null
    $backups = @(Get-ChildItem -LiteralPath $backupRoot -Directory | Sort-Object LastWriteTime)
    if ($backups.Count -ne 2) { throw '恢复后的重新部署未产生第二个备份。' }

    $appRelative = 'goodtrip/app.lua'
    Copy-Item -LiteralPath (Join-Path $backups[-1].FullName $appRelative) -Destination (Join-Path $modRoot $appRelative) -Force
    $rejected = $false
    try {
        & $deployScript -ModPath $modRoot -BackupRoot $backupRoot | Out-Null
    } catch {
        $rejected = $_.Exception.Message -like '*未知或部分部署状态*'
    }
    if (-not $rejected) { throw '部分部署状态未被拒绝。' }

    Write-Output 'PASS: GoodTrip T0 first/idempotent/restore/redeploy/partial-state fixture.'
} finally {
    if (Test-Path -LiteralPath $testRoot) {
        $resolved = [System.IO.Path]::GetFullPath((Get-Item -LiteralPath $testRoot -Force).FullName)
        if (-not (Test-PathInside $resolved $artifactsRoot) -or
            (Get-Item -LiteralPath $resolved -Force).Attributes -band [System.IO.FileAttributes]::ReparsePoint) {
            throw "拒绝清理不安全的 fixture 根目录：$resolved"
        }
        $reparse = @(Get-ChildItem -LiteralPath $resolved -Recurse -Force |
            Where-Object { $_.Attributes -band [System.IO.FileAttributes]::ReparsePoint })
        if ($reparse.Count -ne 0) { throw "拒绝清理含 reparse point 的 fixture：$resolved" }
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
