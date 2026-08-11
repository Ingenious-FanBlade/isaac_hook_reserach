param(
    [Parameter(Mandatory = $true)]
    [string]$ModPath,

    [Parameter(Mandatory = $true)]
    [string]$BackupPath
)

$ErrorActionPreference = 'Stop'
$scriptRoot = [System.IO.Path]::GetFullPath($PSScriptRoot)
$repository = [System.IO.Path]::GetFullPath((Join-Path $scriptRoot '..'))
$bundleRoot = [System.IO.Path]::GetFullPath((Join-Path $repository 'diagnostics\goodtrip-t0'))
$manifestPath = [System.IO.Path]::GetFullPath((Join-Path $bundleRoot 'manifest.json'))
$targetRoot = [System.IO.Path]::GetFullPath($ModPath)
$backupRoot = [System.IO.Path]::GetFullPath($BackupPath)

function Test-PathInside([string]$Candidate, [string]$Parent) {
    $relative = [System.IO.Path]::GetRelativePath($Parent, $Candidate)
    return $relative -ne '..' -and -not $relative.StartsWith("..$([System.IO.Path]::DirectorySeparatorChar)") -and
        -not [System.IO.Path]::IsPathRooted($relative)
}

function Assert-RegularPath([string]$Path, [string]$Description, [bool]$RequireLeaf) {
    $item = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "$Description 是 reparse point：$Path"
    }
    if ($RequireLeaf -and $item.PSIsContainer) { throw "$Description 不是文件：$Path" }
    if (-not $RequireLeaf -and -not $item.PSIsContainer) { throw "$Description 不是目录：$Path" }
}

function Assert-NoReparseAncestors([string]$Path, [string]$Description) {
    $current = [System.IO.Path]::GetFullPath($Path)
    while (-not (Test-Path -LiteralPath $current)) {
        $parent = [System.IO.Path]::GetDirectoryName($current)
        if ([string]::IsNullOrEmpty($parent) -or $parent -eq $current) {
            throw "$Description 没有可验证的现有父目录：$Path"
        }
        $current = $parent
    }
    while (-not [string]::IsNullOrEmpty($current)) {
        $item = Get-Item -LiteralPath $current -Force -ErrorAction Stop
        if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "$Description 的路径链包含 reparse point：$current"
        }
        $parent = [System.IO.Path]::GetDirectoryName($current)
        if ([string]::IsNullOrEmpty($parent) -or $parent -eq $current) { break }
        $current = $parent
    }
}

function Get-Sha256([string]$Path) {
    return (Get-FileHash -Algorithm SHA256 -LiteralPath $Path -ErrorAction Stop).Hash.ToUpperInvariant()
}

function Install-ExactFile([string]$Source, [string]$Target, [string]$ExpectedHash) {
    $targetDirectory = Split-Path -Parent $Target
    Assert-NoReparseAncestors $targetDirectory "恢复目标目录"
    $temporary = [System.IO.Path]::GetFullPath((Join-Path $targetDirectory ('.goodtrip-t0-restore-' + [guid]::NewGuid().ToString('N') + '.tmp')))
    if (-not (Test-PathInside $temporary $targetDirectory)) { throw "恢复临时路径逃逸：$temporary" }
    Copy-Item -LiteralPath $Source -Destination $temporary
    if ((Get-Sha256 $temporary) -ne $ExpectedHash) { throw "恢复临时文件哈希错误：$Target" }
    [System.IO.File]::Move($temporary, $Target, $true)
}

Assert-NoReparseAncestors $targetRoot 'GoodTrip Mod 根目录'
Assert-NoReparseAncestors $backupRoot 'GoodTrip 备份目录'
Assert-RegularPath $targetRoot 'GoodTrip Mod 根目录' $false
Assert-RegularPath $backupRoot 'GoodTrip 备份目录' $false
if ((Test-PathInside $backupRoot $targetRoot) -or (Test-PathInside $targetRoot $backupRoot)) {
    throw '备份目录与 Mod 目录不得互相包含。'
}

$recordPath = [System.IO.Path]::GetFullPath((Join-Path $backupRoot 'deployment.json'))
Assert-RegularPath $recordPath 'deployment.json' $true
$record = Get-Content -LiteralPath $recordPath -Raw | ConvertFrom-Json -Depth 8
if ($record.schemaVersion -ne 1 -and $record.schemaVersion -ne 2) {
    throw "不支持的 deployment schema：$($record.schemaVersion)"
}
if (-not [string]::Equals([System.IO.Path]::GetFullPath([string]$record.targetRoot), $targetRoot,
        [System.StringComparison]::OrdinalIgnoreCase)) {
    throw '备份记录的 targetRoot 与恢复目标不一致。'
}

$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json -Depth 8
$recordsByPath = @{}
foreach ($item in $record.files) {
    if ($recordsByPath.ContainsKey([string]$item.path)) { throw "备份记录路径重复：$($item.path)" }
    $recordsByPath[[string]$item.path] = $item
}
if ($recordsByPath.Count -ne $manifest.files.Count) { throw '备份记录文件数与 manifest 不一致。' }

$entries = @()
foreach ($file in $manifest.files) {
    $relative = [string]$file.path
    if (-not $recordsByPath.ContainsKey($relative)) { throw "备份记录缺少：$relative" }
    $recordItem = $recordsByPath[$relative]
    $target = [System.IO.Path]::GetFullPath((Join-Path $targetRoot $relative))
    $base = [System.IO.Path]::GetFullPath((Join-Path $backupRoot $relative))
    $rollback = [System.IO.Path]::GetFullPath((Join-Path $backupRoot ('restore-rollback\' + $relative)))
    if (-not (Test-PathInside $target $targetRoot) -or -not (Test-PathInside $base $backupRoot) -or
        -not (Test-PathInside $rollback $backupRoot)) {
        throw "恢复路径逃逸：$relative"
    }
    Assert-RegularPath $target "当前 overlay $relative" $true
    $deployedHash = [string]$recordItem.overlaySha256
    if ((Get-Sha256 $target) -ne $deployedHash) { throw "当前 Mod 不是该备份对应的完整部署：$relative" }
    $originalHash = if ($record.schemaVersion -eq 2) {
        if ($null -eq $recordItem.originalSha256) { $null } else { [string]$recordItem.originalSha256 }
    } else {
        if ($null -eq $file.baseSha256) { $null } else { [string]$file.baseSha256 }
    }
    if ([bool]$recordItem.existed) {
        Assert-RegularPath $base "备份基线 $relative" $true
        if ($null -eq $originalHash -or (Get-Sha256 $base) -ne $originalHash) {
            throw "备份原文件哈希错误：$relative"
        }
    } elseif ($null -ne $originalHash -or (Test-Path -LiteralPath $base)) {
        throw "备份的原始缺失状态与 manifest 不一致：$relative"
    }
    $entries += [pscustomobject]@{
        Relative = $relative
        Target = $target
        OverlayHash = $deployedHash
        Base = $base
        Rollback = $rollback
        BaseHash = $originalHash
        Existed = [bool]$recordItem.existed
    }
}

$rollbackRoot = [System.IO.Path]::GetFullPath((Join-Path $backupRoot 'restore-rollback'))
if (Test-Path -LiteralPath $rollbackRoot) { throw "恢复回滚目录已存在：$rollbackRoot" }
New-Item -ItemType Directory -Path $rollbackRoot | Out-Null
Assert-NoReparseAncestors $rollbackRoot '恢复回滚目录'
foreach ($entry in $entries) {
    $rollbackDirectory = Split-Path -Parent $entry.Rollback
    New-Item -ItemType Directory -Path $rollbackDirectory -Force | Out-Null
    Assert-NoReparseAncestors $rollbackDirectory '恢复回滚文件目录'
    Copy-Item -LiteralPath $entry.Target -Destination $entry.Rollback
    if ((Get-Sha256 $entry.Rollback) -ne $entry.OverlayHash) {
        throw "恢复回滚副本哈希错误：$($entry.Relative)"
    }
}

try {
    foreach ($entry in $entries | Where-Object Existed) {
        Install-ExactFile $entry.Base $entry.Target $entry.BaseHash
    }
    foreach ($entry in $entries | Where-Object { -not $_.Existed }) {
        $removed = [System.IO.Path]::GetFullPath((Join-Path $backupRoot ('removed-overlay\' + $entry.Relative)))
        if (-not (Test-PathInside $removed $backupRoot) -or (Test-Path -LiteralPath $removed)) {
            throw "无法保存待移除 overlay：$($entry.Relative)"
        }
        $removedDirectory = Split-Path -Parent $removed
        New-Item -ItemType Directory -Path $removedDirectory -Force | Out-Null
        Assert-NoReparseAncestors $removedDirectory 'removed-overlay 目录'
        [System.IO.File]::Move($entry.Target, $removed, $false)
    }
    foreach ($entry in $entries) {
        if ($entry.Existed) {
            if ((Get-Sha256 $entry.Target) -ne $entry.BaseHash) { throw "恢复后哈希错误：$($entry.Relative)" }
        } elseif (Test-Path -LiteralPath $entry.Target) {
            throw "恢复后文件仍存在：$($entry.Relative)"
        }
    }
} catch {
    $restoreError = $_
    foreach ($entry in $entries) {
        Install-ExactFile $entry.Rollback $entry.Target $entry.OverlayHash
    }
    throw "GoodTrip T0 恢复失败，已重新安装原 overlay：$restoreError"
}

Write-Output "GoodTrip T0 已恢复到部署前基线：$targetRoot"
Write-Output "备份保留于：$backupRoot"
