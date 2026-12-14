[CmdletBinding()]
param([switch]$Analyze, [switch]$CompileOnly)
$ErrorActionPreference = 'Stop'
$project = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$work = (New-Item -ItemType Directory -Force -Path "$project\.lab\wdk").FullName
$obj = (New-Item -ItemType Directory -Force -Path "$project\.lab\native_obj").FullName
$package = (New-Item -ItemType Directory -Force -Path "$project\artifacts\native").FullName
$symbols = (New-Item -ItemType Directory -Force -Path "$project\artifacts\symbols").FullName
$version = '10.0.26100.6584'
$kit = '10.0.26100.0'
$hash = 'C393D03DFB640B5C92F546B32F6770EF68CD3AAF691956E7D66D8E2C28A1B55E'
$archive = "$work\wdk.nupkg"
$wdk = "$work\files\c"
if (-not (Test-Path -LiteralPath $archive)) {
    $url = "https://api.nuget.org/v3-flatcontainer/microsoft.windows.wdk.x64/$version/microsoft.windows.wdk.x64.$version.nupkg"
    Invoke-WebRequest -Uri $url -OutFile $archive
}
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $hash) {
    throw 'WDK package hash mismatch.'
}
if (-not (Test-Path -LiteralPath "$wdk\Include\$kit\km\ntifs.h")) {
    Expand-Archive -LiteralPath $archive -DestinationPath "$work\files" -Force
}
$locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $locator -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC x64 tools are required.' }
$vc = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$envLines = & $env:ComSpec /d /c ('call "' + $vc + '" ' + $kit + ' >nul && set')
if ($LASTEXITCODE) { throw "MSVC or Windows SDK $kit is missing." }
# Limit the environment imported from vcvars to this build process.
$original = @{}
foreach ($line in $envLines) {
    if ($line -match '^(Path|INCLUDE|LIB|LIBPATH|WindowsSdkDir|VCToolsInstallDir)=(.*)$') {
        $original[$Matches[1]] = [Environment]::GetEnvironmentVariable($Matches[1])
        [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2])
    }
}
function Invoke-WdkStep {
    param([string]$Tool, [string[]]$Options)
    & $Tool @Options
    if ($LASTEXITCODE -ne 0) { throw "$Tool failed with exit code $LASTEXITCODE" }
}
Push-Location -LiteralPath $obj
try {
    $inc = "$wdk\Include\$kit"
    $lib = "$wdk\Lib\$kit\km\x64"
    $opts = @('/nologo','/c','/std:c17','/utf-8','/kernel','/Zl','/O2','/Oi','/GS','/guard:cf',
        '/Zi','/W4','/WX','/D_AMD64_','/DAMD64','/D_WIN64',
        '/D_WIN32_WINNT=0x0A00','/DNTDDI_VERSION=0x0A000010','/DWINVER=0x0A00',
        '/external:W0',"/external:I$inc\km","/external:I$inc\shared",
        "/external:I$env:WindowsSdkDir\Include\$kit\shared", "/Fd$obj\F2fsRo-compile.pdb")
    if ($Analyze) { $opts += @('/analyze','/analyze:external-') }
    $sources = @('f2core','f2lz4','f2zstd','open','query','volume','driver')
    $objects = @()
    foreach ($source in $sources) {
        $inputFile = "$PSScriptRoot\$source.c"
        if ($CompileOnly -and -not (Test-Path -LiteralPath $inputFile)) { continue }
        $objects += "$obj\$source.obj"
        Invoke-WdkStep cl.exe ($opts + @("/Fo$obj\$source.obj",$inputFile))
    }
    if ($CompileOnly) { return }
    $link = @('/nologo','/driver','/machine:x64','/subsystem:native,10.00','/entry:GsDriverEntry',
        '/nodefaultlib','/dynamicbase','/nxcompat','/guard:cf','/release','/incremental:no',
        '/opt:ref','/opt:icf','/debug:full','/pdbaltpath:%_PDB%','/wx',"/map:$obj\F2fsRo.map",
        "/out:$package\F2fsRo.sys","/pdb:$symbols\F2fsRo.pdb",
        "$lib\ntoskrnl.lib","$lib\hal.lib","$lib\ntstrsafe.lib","$lib\bufferoverflowfastfailk.lib")
    Invoke-WdkStep link.exe ($link + $objects)
    $inf = "$package\F2fsRo.inf"
    [IO.File]::WriteAllText($inf, ([IO.File]::ReadAllText("$PSScriptRoot\F2fsRo.inf") -replace "\r?\n", [Environment]::NewLine), [Text.Encoding]::ASCII)
    Invoke-WdkStep "$wdk\tools\$kit\x64\infverif.exe" @('/w',$inf)
    Invoke-WdkStep "$wdk\bin\$kit\x86\Inf2Cat.exe" @("/driver:$package",'/os:10_GE_X64','/uselocaltime')
    Get-FileHash -LiteralPath "$package\F2fsRo.sys",$inf,"$package\F2fsRo.cat" | Format-Table Hash,Path -AutoSize
    Write-Output 'Development package only. No signing, installation or change to the boot configuration.'
} finally {
    Pop-Location
    foreach ($key in $original.Keys) { [Environment]::SetEnvironmentVariable($key,$original[$key]) }
}
