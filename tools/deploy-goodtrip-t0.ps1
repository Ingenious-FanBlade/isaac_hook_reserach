param(
    [Parameter(Mandatory = $true)]
    [string]$ModPath,

    [Parameter(Mandatory = $true)]
    [string]$BackupRoot
)

$ErrorActionPreference = 'Stop'
$scriptRoot = [System.IO.Path]::GetFullPath($PSScriptRoot)
$repository = [System.IO.Path]::GetFullPath((Join-Path $scriptRoot '..'))
$bundleRoot = [System.IO.Path]::GetFullPath((Join-Path $repository 'diagnostics\goodtrip-t0'))
$overlayRoot = [System.IO.Path]::GetFullPath((Join-Path $bundleRoot 'overlay'))
$manifestPath = [System.IO.Path]::GetFullPath((Join-Path $bundleRoot 'manifest.json'))
$targetRoot = [System.IO.Path]::GetFullPath($ModPath)
$backupRootPath = [System.IO.Path]::GetFullPath($BackupRoot)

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
    if ($RequireLeaf -and $item.PSIsContainer) {
        throw "$Description 不是文件：$Path"
    }
    if (-not $RequireLeaf -and -not $item.PSIsContainer) {
        throw "$Description 不是目录：$Path"
    }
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

Assert-NoReparseAncestors $targetRoot 'GoodTrip Mod 根目录'
Assert-RegularPath $targetRoot 'GoodTrip Mod 根目录' $false
if ((Test-PathInside $backupRootPath $targetRoot) -or (Test-PathInside $targetRoot $backupRootPath)) {
    throw '备份目录与 Mod 目录不得互相包含。'
}
Assert-NoReparseAncestors $backupRootPath '备份根目录'
if (Test-Path -LiteralPath $backupRootPath) {
    Assert-RegularPath $backupRootPath '备份根目录' $false
} else {
    New-Item -ItemType Directory -Path $backupRootPath -Force | Out-Null
    Assert-RegularPath $backupRootPath '备份根目录' $false
}
Assert-NoReparseAncestors $overlayRoot 'overlay 根目录'
Assert-NoReparseAncestors $manifestPath 'T0 manifest'
Assert-RegularPath $manifestPath 'T0 manifest' $true
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json -Depth 8
if ($manifest.schemaVersion -ne 1) {
    throw "不支持的 manifest schema：$($manifest.schemaVersion)"
}

$metadataPath = [System.IO.Path]::GetFullPath((Join-Path $targetRoot 'metadata.xml'))
if (-not (Test-PathInside $metadataPath $targetRoot)) {
    throw 'metadata.xml 逃逸 Mod 根目录。'
}
Assert-RegularPath $metadataPath 'GoodTrip metadata.xml' $true
if ((Get-Sha256 $metadataPath) -ne $manifest.mod.metadataSha256) {
    throw 'GoodTrip metadata.xml SHA-256 与锁定的 2.2.41 基线不符。'
}
[xml]$metadata = Get-Content -LiteralPath $metadataPath -Raw
if ([string]$metadata.metadata.version -ne [string]$manifest.mod.metadataVersion) {
    throw "GoodTrip 版本不是 $($manifest.mod.metadataVersion)。"
}

$entries = @()
foreach ($file in $manifest.files) {
    $relative = [string]$file.path
    if ([string]::IsNullOrWhiteSpace($relative) -or [System.IO.Path]::IsPathRooted($relative)) {
        throw "manifest 包含非法相对路径：$relative"
    }
    $target = [System.IO.Path]::GetFullPath((Join-Path $targetRoot $relative))
    $source = [System.IO.Path]::GetFullPath((Join-Path $overlayRoot $relative))
    if (-not (Test-PathInside $target $targetRoot) -or -not (Test-PathInside $source $overlayRoot)) {
        throw "manifest 路径逃逸：$relative"
    }
    Assert-NoReparseAncestors (Split-Path -Parent $target) "目标 $relative"
    Assert-NoReparseAncestors (Split-Path -Parent $source) "overlay $relative"
    Assert-RegularPath $source "overlay $relative" $true
    if ((Get-Sha256 $source) -ne [string]$file.overlaySha256) {
        throw "overlay SHA-256 与 manifest 不符：$relative"
    }
    $exists = Test-Path -LiteralPath $target -PathType Leaf
    if ($exists) {
        Assert-RegularPath $target "目标 $relative" $true
    } elseif (Test-Path -LiteralPath $target) {
        throw "目标不是普通文件：$target"
    }
    $hash = if ($exists) { Get-Sha256 $target } else { $null }
    $upgradeHashes = @()
    if ($null -ne $file.upgradeFromSha256) {
        foreach ($upgradeHashValue in @($file.upgradeFromSha256)) {
            $upgradeHash = ([string]$upgradeHashValue).ToUpperInvariant()
            if ($upgradeHash -notmatch '^[0-9A-F]{64}$') {
                throw "manifest 包含非法 upgrade SHA-256：$relative"
            }
            $upgradeHashes += $upgradeHash
        }
    }
    $state = if ($hash -eq [string]$file.overlaySha256) {
        'overlay'
    } elseif ($null -eq $file.baseSha256 -and -not $exists) {
        'base'
    } elseif ($null -ne $file.baseSha256 -and $hash -eq [string]$file.baseSha256) {
        'base'
    } elseif ($exists -and $upgradeHashes -contains $hash) {
        'upgrade'
    } else {
        'unknown'
    }
    $entries += [pscustomobject]@{
        Relative = $relative
        Source = $source
        Target = $target
        Existed = $exists
        CurrentHash = $hash
        State = $state
        OverlayHash = [string]$file.overlaySha256
        UpgradeHashes = $upgradeHashes
    }
}

$states = @($entries | Select-Object -ExpandProperty State -Unique)
if ($states.Count -eq 1 -and $states[0] -eq 'overlay') {
    Write-Output "GoodTrip T0 已完整部署：$targetRoot"
    return
}
$sourceState = $null
if ($states.Count -eq 1 -and $states[0] -eq 'base') {
    $sourceState = 'base'
} else {
    $upgradeEntries = @($entries | Where-Object { $_.UpgradeHashes.Count -gt 0 })
    $unchangedEntries = @($entries | Where-Object { $_.UpgradeHashes.Count -eq 0 })
    $isKnownUpgrade = $upgradeEntries.Count -gt 0 -and
        @($upgradeEntries | Where-Object State -ne 'upgrade').Count -eq 0 -and
        @($unchangedEntries | Where-Object State -ne 'overlay').Count -eq 0
    if ($isKnownUpgrade) { $sourceState = 'known-upgrade' }
}
if ($null -eq $sourceState) {
    $detail = $entries | ForEach-Object { "$($_.Relative)=$($_.State)" }
    throw "GoodTrip 处于未知或部分部署状态；未写入任何文件：$($detail -join ', ')"
}

$timestamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$backupPath = [System.IO.Path]::GetFullPath((Join-Path $backupRootPath "goodtrip-t0-$timestamp"))
if (-not (Test-PathInside $backupPath $backupRootPath) -or (Test-Path -LiteralPath $backupPath)) {
    throw "备份目标无效或已存在：$backupPath"
}
New-Item -ItemType Directory -Path $backupPath | Out-Null
Copy-Item -LiteralPath $metadataPath -Destination (Join-Path $backupPath 'metadata.xml') -Force
foreach ($entry in $entries) {
    if (-not $entry.Existed) { continue }
    $backupFile = [System.IO.Path]::GetFullPath((Join-Path $backupPath $entry.Relative))
    if (-not (Test-PathInside $backupFile $backupPath)) {
        throw "备份路径逃逸：$($entry.Relative)"
    }
    $backupDirectory = Split-Path -Parent $backupFile
    New-Item -ItemType Directory -Path $backupDirectory -Force | Out-Null
    Copy-Item -LiteralPath $entry.Target -Destination $backupFile -Force
}
$deploymentRecord = [ordered]@{
    schemaVersion = 2
    targetRoot = $targetRoot
    createdAt = (Get-Date).ToString('o')
    sourceState = $sourceState
    files = @($entries | ForEach-Object {
        [ordered]@{
            path = $_.Relative
            existed = $_.Existed
            originalSha256 = $_.CurrentHash
            overlaySha256 = $_.OverlayHash
        }
    })
}
$deploymentRecord | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $backupPath 'deployment.json') -Encoding UTF8

$installed = @()
try {
    foreach ($entry in $entries) {
        $targetDirectory = Split-Path -Parent $entry.Target
        New-Item -ItemType Directory -Path $targetDirectory -Force | Out-Null
        $temporary = [System.IO.Path]::GetFullPath((Join-Path $targetDirectory ('.goodtrip-t0-' + [guid]::NewGuid().ToString('N') + '.tmp')))
        if (-not (Test-PathInside $temporary $targetDirectory)) {
            throw "临时路径逃逸：$temporary"
        }
        Assert-NoReparseAncestors $targetDirectory "目标目录 $($entry.Relative)"
        Copy-Item -LiteralPath $entry.Source -Destination $temporary
        if ((Get-Sha256 $temporary) -ne $entry.OverlayHash) {
            throw "临时文件复验失败：$($entry.Relative)"
        }
        [System.IO.File]::Move($temporary, $entry.Target, $true)
        $installed += $entry
    }
    foreach ($entry in $entries) {
        if ((Get-Sha256 $entry.Target) -ne $entry.OverlayHash) {
            throw "部署后 SHA-256 复验失败：$($entry.Relative)"
        }
    }
} catch {
    $deploymentError = $_
    foreach ($entry in $installed) {
        $backupFile = [System.IO.Path]::GetFullPath((Join-Path $backupPath $entry.Relative))
        if ($entry.Existed) {
            Copy-Item -LiteralPath $backupFile -Destination $entry.Target -Force
        } elseif (Test-Path -LiteralPath $entry.Target -PathType Leaf) {
            Remove-Item -LiteralPath $entry.Target -Force
        }
    }
    throw "GoodTrip T0 部署失败，已尝试恢复备份：$deploymentError"
}

Write-Output "GoodTrip T0 部署完成：$targetRoot"
Write-Output "可恢复备份：$backupPath"
