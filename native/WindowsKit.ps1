# SPDX-License-Identifier: GPL-3.0-only
# One x64 toolchain for the driver and both test harnesses. Servicing
# updates may have different revisions under the same kit directory.
function Invoke-F2KitBuild {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][scriptblock]$Action,
        [string]$VisualStudioPath,
        [switch]$DriverKit
    )
    $kit = '10.0.28000.0'
    if (!$VisualStudioPath) {
        $locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (!(Test-Path -LiteralPath $locator -PathType Leaf)) { throw "Missing Visual Studio locator: $locator" }
        $VisualStudioPath = & $locator -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($LASTEXITCODE -or !$VisualStudioPath) { throw 'Visual Studio with MSVC x64 tools is required.' }
    }
    $vc = Join-Path $VisualStudioPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (!(Test-Path -LiteralPath $vc -PathType Leaf)) { throw "Missing MSVC environment script: $vc" }
    $lines = & $env:ComSpec /d /c ('call "' + $vc + '" ' + $kit + ' >nul && set')
    if ($LASTEXITCODE) { throw "Cannot select MSVC and Windows SDK $kit with $vc." }
    $selected = @{}
    foreach ($line in $lines) {
        if ($line -match '^(Path|INCLUDE|LIB|LIBPATH|WindowsSdkDir|WindowsSDKVersion|VCToolsInstallDir|UCRTVersion|UniversalCRTSdkDir)=(.+)$') {
            $selected[$Matches[1]] = $Matches[2]
        }
    }
    foreach ($key in 'Path','INCLUDE','LIB','VCToolsInstallDir','WindowsSdkDir','WindowsSDKVersion','UCRTVersion') {
        if (!$selected[$key]) { throw "MSVC did not provide $key for Windows SDK $kit." }
    }
    if ($selected.WindowsSDKVersion.TrimEnd('\') -ne $kit -or $selected.UCRTVersion -ne $kit) {
        throw "Expected SDK and UCRT $kit. vcvars selected $($selected.WindowsSDKVersion) and $($selected.UCRTVersion)."
    }
    $root = $selected.WindowsSdkDir
    $tools = [pscustomobject]@{
        Compiler = Join-Path $selected.VCToolsInstallDir 'bin\Hostx64\x64\cl.exe'
        Linker = Join-Path $selected.VCToolsInstallDir 'bin\Hostx64\x64\link.exe'
        Include = Join-Path $root "Include\$kit"
        Library = Join-Path $root "Lib\$kit\km\x64"
        InfVerif = Join-Path $root "Tools\$kit\x64\InfVerif.exe"
        Inf2Cat = Join-Path $root "bin\$kit\x86\Inf2Cat.exe"
        # The Windows API target is independent of the build kit.
        Ntddi = '/DNTDDI_VERSION=0x0A000010'
    }
    $rc = Join-Path $root "bin\$kit\x64\rc.exe"
    $required = @($tools.Compiler, $tools.Linker, $rc, "$($tools.Include)\um\Windows.h",
        "$($tools.Include)\shared\sdkddkver.h", "$root\Lib\$kit\um\x64\kernel32.lib")
    if ($DriverKit) {
        $required += @("$($tools.Include)\km\ntifs.h", $tools.InfVerif, $tools.Inf2Cat)
        foreach ($file in 'ntoskrnl.lib','hal.lib','ntstrsafe.lib','bufferoverflowfastfailk.lib') {
            $required += Join-Path $tools.Library $file
        }
    }
    $missing = @($required | Where-Object { !(Test-Path -LiteralPath $_ -PathType Leaf) })
    if ($missing.Count) { throw "Missing build components for $kit in $($missing -join ', ')" }
    $version = "SDK $((Get-Item -LiteralPath $rc).VersionInfo.ProductVersion)"
    if ($DriverKit) { $version += " / WDK $((Get-Item -LiteralPath $tools.InfVerif).VersionInfo.ProductVersion)" }
    Write-Output "$version / x64 / $($tools.Include)"
    $original = @{}
    try {
        foreach ($key in $selected.Keys) {
            $original[$key] = [Environment]::GetEnvironmentVariable($key)
            [Environment]::SetEnvironmentVariable($key, $selected[$key])
        }
        & $Action $tools
    } finally {
        foreach ($key in $original.Keys) { [Environment]::SetEnvironmentVariable($key, $original[$key]) }
    }
}

function Invoke-F2BuildTool {
    param([string]$Tool, [string[]]$Options)
    & $Tool @Options
    if ($LASTEXITCODE) { throw "$Tool failed with exit code $LASTEXITCODE" }
}
