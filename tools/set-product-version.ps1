[CmdletBinding(DefaultParameterSetName = 'Set')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Set')]
    [ValidatePattern('^\d+\.\d+\.\d+$')]
    [string]$Version,

    [Parameter(Mandatory, ParameterSetName = 'Check')]
    [switch]$Check
)

$ErrorActionPreference = 'Stop'

$repository = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$versionPath = [System.IO.Path]::GetFullPath((Join-Path $repository 'VERSION'))
$cargoManifestPath = [System.IO.Path]::GetFullPath(
    (Join-Path $repository 'online-sync\Cargo.toml'))
$cargoLockPath = [System.IO.Path]::GetFullPath(
    (Join-Path $repository 'online-sync\Cargo.lock'))
$localPackages = @(
    'issac-online-sync',
    'issac-online-sync-core',
    'issac-online-sync-helper'
)

function Read-RequiredText([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "缺少版本同步文件：$Path"
    }
    return [System.IO.File]::ReadAllText($Path)
}

function Get-RootVersion {
    $rootVersion = (Read-RequiredText $versionPath).Trim()
    if ($rootVersion -notmatch '^\d+\.\d+\.\d+$') {
        throw "VERSION 不是语义化版本：$rootVersion"
    }
    return $rootVersion
}

function Get-CargoWorkspaceVersion([string]$Manifest) {
    $match = [System.Text.RegularExpressions.Regex]::Match(
        $Manifest,
        '(?ms)^\[workspace\.package\]\r?\n(?:(?!^\[).)*?^version\s*=\s*"([^"]+)"\s*$')
    if (-not $match.Success) {
        throw 'Cargo.toml 缺少唯一的 [workspace.package] version。'
    }
    return $match.Groups[1].Value
}

function Get-LocalPackageVersion([string]$Lock, [string]$Package) {
    $escapedPackage = [System.Text.RegularExpressions.Regex]::Escape($Package)
    $matches = [System.Text.RegularExpressions.Regex]::Matches(
        $Lock,
        "(?ms)^\[\[package\]\]\r?\nname = `"$escapedPackage`"\r?\nversion = `"([^`"]+)`"")
    if ($matches.Count -ne 1) {
        throw "Cargo.lock 中本地包 $Package 的条目数不是 1。"
    }
    return $matches[0].Groups[1].Value
}

function Assert-VersionSynchronized([string]$ExpectedVersion) {
    $manifest = Read-RequiredText $cargoManifestPath
    $workspaceVersion = Get-CargoWorkspaceVersion $manifest
    if ($workspaceVersion -ne $ExpectedVersion) {
        throw "Cargo workspace 版本 $workspaceVersion 与 VERSION $ExpectedVersion 不一致。"
    }

    $lock = Read-RequiredText $cargoLockPath
    foreach ($package in $localPackages) {
        $packageVersion = Get-LocalPackageVersion $lock $package
        if ($packageVersion -ne $ExpectedVersion) {
            throw "Cargo.lock 本地包 $package 版本 $packageVersion 与 VERSION $ExpectedVersion 不一致。"
        }
    }
}

if ($Check) {
    $expectedVersion = Get-RootVersion
    Assert-VersionSynchronized $expectedVersion
    Write-Output "PASS: 产品版本已统一为 $expectedVersion。"
    exit 0
}

$manifest = Read-RequiredText $cargoManifestPath
$workspaceVersion = Get-CargoWorkspaceVersion $manifest
$manifestPattern = '(?ms)(^\[workspace\.package\]\r?\n(?:(?!^\[).)*?^version\s*=\s*")[^"]+("\s*$)'
$updatedManifest = [System.Text.RegularExpressions.Regex]::Replace(
    $manifest,
    $manifestPattern,
    "`${1}$Version`${2}",
    1)
if ($updatedManifest -eq $manifest -and $workspaceVersion -ne $Version) {
    throw '无法更新 Cargo workspace 版本。'
}

$lock = Read-RequiredText $cargoLockPath
$updatedLock = $lock
foreach ($package in $localPackages) {
    [void](Get-LocalPackageVersion $updatedLock $package)
    $escapedPackage = [System.Text.RegularExpressions.Regex]::Escape($package)
    $pattern = "(?ms)(^\[\[package\]\]\r?\nname = `"$escapedPackage`"\r?\nversion = `")[^`"]+(`")"
    $updatedLock = [System.Text.RegularExpressions.Regex]::Replace(
        $updatedLock,
        $pattern,
        "`${1}$Version`${2}",
        1)
}

$utf8NoBom = [System.Text.UTF8Encoding]::new($false)
[System.IO.File]::WriteAllText($versionPath, "$Version`n", $utf8NoBom)
[System.IO.File]::WriteAllText($cargoManifestPath, $updatedManifest, $utf8NoBom)
[System.IO.File]::WriteAllText($cargoLockPath, $updatedLock, $utf8NoBom)

Assert-VersionSynchronized $Version
Write-Output "PASS: 产品版本已设置为 $Version。"
