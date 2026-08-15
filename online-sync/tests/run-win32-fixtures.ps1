param([ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug')

$ErrorActionPreference = 'Stop'
$workspace = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$repository = [System.IO.Path]::GetFullPath((Join-Path $workspace '..'))
$productVersion = [System.IO.File]::ReadAllText(
    [System.IO.Path]::GetFullPath((Join-Path $repository 'VERSION'))).Trim()
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$msbuild = (& $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1)
if (-not $msbuild) { throw '找不到 MSBuild。' }

$fixtureSource = Join-Path $PSScriptRoot 'win32-fixtures'
$fixtureOutput = Join-Path $repository "out\$productVersion\obj\online-sync-win32-fixtures"
$helper = Join-Path $repository "out\$productVersion\$Configuration\IssacOnlineSync.Helper.x86.exe"
if (-not (Test-Path -LiteralPath $helper -PathType Leaf)) { throw "缺少 Helper：$helper" }

& $msbuild (Join-Path $fixtureSource 'Host.vcxproj') /m /nr:false /p:Configuration=Release /p:Platform=Win32
if ($LASTEXITCODE -ne 0) { throw '测试宿主构建失败。' }
& $msbuild (Join-Path $fixtureSource 'Native.vcxproj') /m /nr:false /p:Configuration=Release /p:Platform=Win32
if ($LASTEXITCODE -ne 0) { throw '测试 DLL 构建失败。' }

$builtHost = Join-Path $fixtureOutput 'IssacOnlineSync.TestHost.exe'
$builtDll = Join-Path $fixtureOutput 'IssacOnlineSync.TestNative.dll'
$tempRoot = [System.IO.Path]::GetFullPath([System.IO.Path]::GetTempPath())
$testRoot = [System.IO.Path]::GetFullPath((Join-Path $tempRoot ("issac-online-sync-fixture-" + [guid]::NewGuid().ToString('N'))))
if (-not $testRoot.StartsWith($tempRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw '拒绝在系统临时目录之外创建 fixture。'
}
New-Item -ItemType Directory -Path $testRoot | Out-Null
$hostPath = Join-Path $testRoot 'isaac-ng.exe'
$dllPath = Join-Path $testRoot 'IsaacSync.Native.dll'
Copy-Item -LiteralPath $builtHost -Destination $hostPath
Copy-Item -LiteralPath $builtDll -Destination $dllPath

$hosts = [System.Collections.Generic.List[System.Diagnostics.Process]]::new()
$foreignMapping = $null

function Start-Helper([string]$Operation, [int]$TargetPid) {
    $start = [System.Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $helper
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardInput = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = [System.Diagnostics.Process]::new()
    $process.StartInfo = $start
    if (-not $process.Start()) { throw '无法启动 Helper。' }
    $request = @{
        protocol = 1
        operation = $Operation
        pid = $TargetPid
        dllPath = $dllPath
    } | ConvertTo-Json -Compress
    $process.StandardInput.WriteLine($request)
    $process.StandardInput.Close()
    return $process
}

function Complete-Helper([System.Diagnostics.Process]$Process) {
    $stdout = $Process.StandardOutput.ReadToEnd()
    $stderr = $Process.StandardError.ReadToEnd()
    $Process.WaitForExit()
    $lines = @($stdout -split "`r?`n" | Where-Object { $_.Trim().Length -ne 0 })
    if ($lines.Count -ne 1) { throw "Helper stdout 行数错误：$($lines.Count)" }
    $response = $lines[0] | ConvertFrom-Json
    if ($Process.ExitCode -ne 0 -or -not $response.ok -or $response.protocol -ne 1) {
        throw "Helper 失败：exit=$($Process.ExitCode), stdout=$stdout, stderr=$stderr"
    }
    return $response
}

function Start-Host {
    $process = Start-Process -FilePath $hostPath -WindowStyle Hidden -PassThru
    $hosts.Add($process)
    Start-Sleep -Milliseconds 100
    return $process
}

function Open-And-Check-Mapping([int]$TargetPid) {
    $name = "Local\IsaacSync.$productVersion.$TargetPid"
    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $deadline) {
        try {
            $mapping = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting($name)
            $accessor = $mapping.CreateViewAccessor()
            try {
                if ($accessor.ReadUInt32(0) -ne 0x30315349 -or
                    $accessor.ReadUInt32(4) -ne 5 -or
                    $accessor.ReadUInt32(8) -ne 1967200 -or
                    $accessor.ReadUInt32(12) -ne $TargetPid -or
                    $accessor.ReadInt32(16) -ne 2) {
                    throw 'fixture mapping header/state 不匹配。'
                }
                if ($accessor.ReadInt64(40) -ne 1 -or
                    $accessor.ReadInt64(1120) -ne 1 -or
                    $accessor.ReadUInt32(1120 + 16) -ne 45 -or
                    $accessor.ReadUInt32(1120 + 96) -ne 2 -or
                    $accessor.ReadUInt32(1120 + 100) -ne 0 -or
                    $accessor.ReadUInt64(1120 + 104) -ne 0x3FF8000000000000) {
                    throw "fixture $productVersion typed event 不匹配。"
                }
            } finally {
                $accessor.Dispose()
            }
            return $mapping
        } catch [System.IO.FileNotFoundException] {
            Start-Sleep -Milliseconds 25
        }
    }
    throw "5 秒内未出现 mapping：$name"
}

function Assert-MappingMissing([int]$TargetPid) {
    try {
        $mapping = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting(
            "Local\IsaacSync.$productVersion.$TargetPid")
        $mapping.Dispose()
        throw "mapping 仍存在：$TargetPid"
    } catch [System.IO.FileNotFoundException] {
    }
}

function Has-NativeModule([int]$TargetPid) {
    $process = [System.Diagnostics.Process]::GetProcessById($TargetPid)
    $process.Refresh()
    return @($process.Modules | Where-Object { $_.ModuleName -ieq 'IsaacSync.Native.dll' }).Count -eq 1
}

try {
    $singleHost = Start-Host
    $foreignMapping = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew(
        "Local\IsaacSync.Foreign.$($singleHost.Id)", 1901648)
    $foreignAccessor = $foreignMapping.CreateViewAccessor()
    try {
        $foreignAccessor.Write(0, [uint32]0x58465349)
        $foreignAccessor.Write(4, [uint32]99)
        $foreignAccessor.Write(8, [uint32]1901648)
        $foreignAccessor.Write(12, [uint32]$singleHost.Id)
    } finally {
        $foreignAccessor.Dispose()
    }
    Complete-Helper (Start-Helper 'inject' $singleHost.Id) | Out-Null
    $mapping = Open-And-Check-Mapping $singleHost.Id
    $mapping.Dispose()
    $foreignAccessor = $foreignMapping.CreateViewAccessor()
    try {
        if ($foreignAccessor.ReadUInt32(0) -ne 0x58465349 -or
            $foreignAccessor.ReadUInt32(4) -ne 99) {
            throw "$productVersion 注入错误修改了异构 mapping。"
        }
    } finally {
        $foreignAccessor.Dispose()
    }
    if (-not (Has-NativeModule $singleHost.Id)) { throw '真实 LoadLibrary 后找不到模块。' }
    Complete-Helper (Start-Helper 'unload' $singleHost.Id) | Out-Null
    if (Has-NativeModule $singleHost.Id) { throw 'shutdown 成功后模块仍存在。' }
    Assert-MappingMissing $singleHost.Id
    $foreignMapping.Dispose()
    $foreignMapping = $null

    $first = Start-Host
    $second = Start-Host
    $firstHelper = Start-Helper 'inject' $first.Id
    $secondHelper = Start-Helper 'inject' $second.Id
    Complete-Helper $firstHelper | Out-Null
    Complete-Helper $secondHelper | Out-Null
    (Open-And-Check-Mapping $first.Id).Dispose()
    (Open-And-Check-Mapping $second.Id).Dispose()
    Stop-Process -Id $first.Id
    Stop-Process -Id $second.Id
    $first.WaitForExit()
    $second.WaitForExit()
    Assert-MappingMissing $first.Id
    Assert-MappingMissing $second.Id
    Write-Output "PASS: Helper $productVersion LoadLibrary/typed mapping/foreign isolation/shutdown/multi-host cleanup."
} finally {
    if ($null -ne $foreignMapping) {
        $foreignMapping.Dispose()
    }
    foreach ($process in $hosts) {
        if (-not $process.HasExited) {
            Stop-Process -Id $process.Id
            $process.WaitForExit()
        }
        $process.Dispose()
    }
    $item = Get-Item -LiteralPath $testRoot -Force
    if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw '拒绝清理 reparse-point fixture 目录。'
    }
    Remove-Item -LiteralPath $testRoot -Recurse -Force
}
