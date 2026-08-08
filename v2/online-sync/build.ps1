param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Debug',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$workspace = [System.IO.Path]::GetFullPath($PSScriptRoot)
$repository = [System.IO.Path]::GetFullPath((Join-Path $workspace '..\..'))
$output = [System.IO.Path]::GetFullPath((Join-Path $repository "out\M5-fixed\$Configuration"))
$objectRoot = [System.IO.Path]::GetFullPath((Join-Path $repository 'out\M5-fixed\obj'))
$targetRoot = [System.IO.Path]::GetFullPath((Join-Path $objectRoot 'cargo-target'))
$cargoHome = [System.IO.Path]::GetFullPath((Join-Path $objectRoot 'cargo-home'))
$stage = [System.IO.Path]::GetFullPath((Join-Path $objectRoot "online-sync-stage\$Configuration-$PID"))
$mainDelivery = [System.IO.Path]::GetFullPath((Join-Path $output 'IssacOnlineSync.exe'))
$helperDelivery = [System.IO.Path]::GetFullPath((Join-Path $output 'IssacOnlineSync.Helper.x86.exe'))
$oldDeliveries = @(
    'IsaacSyncV2.Injector.exe',
    'IsaacSyncV2.Injector.dll',
    'IsaacSyncV2.Injector.deps.json',
    'IsaacSyncV2.Injector.runtimeconfig.json',
    'IsaacSyncV2.Injector.pdb'
) | ForEach-Object { [System.IO.Path]::GetFullPath((Join-Path $output $_)) }
$intermediateDeliveries = @(
    'IsaacSyncV2.Native.exp',
    'IsaacSyncV2.Native.lib',
    'IsaacSyncV2.Native.pdb',
    'IsaacSyncV2.Native.Tests.pdb'
) | ForEach-Object { [System.IO.Path]::GetFullPath((Join-Path $output $_)) }

foreach ($path in @($output, $objectRoot, $targetRoot, $cargoHome, $stage)) {
    if (-not $path.StartsWith([System.IO.Path]::GetFullPath((Join-Path $repository 'out\M5-fixed')), [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "拒绝使用 M5-fixed 输出根之外的路径：$path"
    }
}

function Remove-ExactFile([string]$Path) {
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        Remove-Item -LiteralPath $Path -Force
    }
}

if ($Clean) {
    Remove-ExactFile $mainDelivery
    Remove-ExactFile $helperDelivery
    if (Test-Path -LiteralPath $stage -PathType Container) {
        Remove-Item -LiteralPath $stage -Recurse -Force
    }
    exit 0
}

try {
    $version = (& rustc +stable --version 2>&1 | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or -not $version.StartsWith('rustc 1.96.0 ')) {
        throw "IssacOnlineSync 要求 Rust 1.96.0，当前 stable 为：$version"
    }
    $env:RUSTUP_TOOLCHAIN = 'stable'
    $env:CARGO_HOME = $cargoHome
    $env:CARGO_NET_GIT_FETCH_WITH_CLI = 'true'
    $cargoArguments = @(
        'build',
        '--locked',
        '--manifest-path', (Join-Path $workspace 'Cargo.toml'),
        '--target-dir', $targetRoot
    )
    if ($Configuration -eq 'Release') {
        $cargoArguments += '--release'
        $profile = 'release'
    } else {
        $profile = 'debug'
    }

    & cargo @cargoArguments -p issac-online-sync --target x86_64-pc-windows-msvc
    if ($LASTEXITCODE -ne 0) { throw 'x64 主程序构建失败。' }
    & cargo @cargoArguments -p issac-online-sync-helper --target i686-pc-windows-msvc
    if ($LASTEXITCODE -ne 0) { throw 'i686 Helper 构建失败。' }

    if (Test-Path -LiteralPath $stage -PathType Container) {
        Remove-Item -LiteralPath $stage -Recurse -Force
    }
    New-Item -ItemType Directory -Path $stage -Force | Out-Null
    $mainBuilt = Join-Path $targetRoot "x86_64-pc-windows-msvc\$profile\issac-online-sync.exe"
    $helperBuilt = Join-Path $targetRoot "i686-pc-windows-msvc\$profile\issac-online-sync-helper.exe"
    if (-not (Test-Path -LiteralPath $mainBuilt -PathType Leaf)) { throw "缺少构建产物：$mainBuilt" }
    if (-not (Test-Path -LiteralPath $helperBuilt -PathType Leaf)) { throw "缺少构建产物：$helperBuilt" }
    Copy-Item -LiteralPath $mainBuilt -Destination (Join-Path $stage 'IssacOnlineSync.exe')
    Copy-Item -LiteralPath $helperBuilt -Destination (Join-Path $stage 'IssacOnlineSync.Helper.x86.exe')

    New-Item -ItemType Directory -Path $output -Force | Out-Null
    Move-Item -LiteralPath (Join-Path $stage 'IssacOnlineSync.exe') -Destination $mainDelivery -Force
    Move-Item -LiteralPath (Join-Path $stage 'IssacOnlineSync.Helper.x86.exe') -Destination $helperDelivery -Force
    foreach ($oldDelivery in $oldDeliveries) {
        Remove-ExactFile $oldDelivery
    }
    foreach ($intermediateDelivery in $intermediateDeliveries) {
        Remove-ExactFile $intermediateDelivery
    }
    Remove-Item -LiteralPath $stage -Recurse -Force
} catch {
    Remove-ExactFile $mainDelivery
    Remove-ExactFile $helperDelivery
    if (Test-Path -LiteralPath $stage -PathType Container) {
        Remove-Item -LiteralPath $stage -Recurse -Force
    }
    throw
}
