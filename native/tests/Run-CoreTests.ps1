[CmdletBinding()]
param([string]$VisualStudioPath)
$ErrorActionPreference = 'Stop'
if (-not $VisualStudioPath) {
    $locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $locator -PathType Leaf)) {
        throw 'Specify the Visual Studio installation directory with -VisualStudioPath.'
    }
    $VisualStudioPath = & $locator -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($LASTEXITCODE -ne 0 -or -not $VisualStudioPath) {
        throw 'Visual Studio with MSVC x64 tools is required. You can specify -VisualStudioPath.'
    }
}
$toolchain = Join-Path $VisualStudioPath 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $toolchain -PathType Leaf)) {
    throw "Missing MSVC environment script at $toolchain"
}
$native = (Resolve-Path -LiteralPath "$PSScriptRoot\..").Path
$output = New-Item -Force -ItemType Directory -Path "$native\..\.lab\native_tests"
$batch = Join-Path $output.FullName 'build-test-dll.cmd'
$dll = Join-Path $output.FullName 'f2core-tests.dll'
$buildCommands = @(
    '@echo off'
    "call `"$toolchain`" > nul"
    'if errorlevel 1 exit /b %errorlevel%'
    "cd /d `"$($output.FullName)`""
    'if errorlevel 1 exit /b %errorlevel%'
    "cl.exe /nologo /std:c17 /utf-8 /O2 /W4 /WX /LD `"$native\f2core.c`" `"$native\f2lz4.c`" `"$native\f2zstd.c`" `"$PSScriptRoot\bridge.c`" /Fe:`"$dll`" /link /EXPORT:f2_mount /EXPORT:f2_inode /EXPORT:f2_read /EXPORT:f2_read_cancellable /EXPORT:f2_next /EXPORT:f2_lz4_decode /EXPORT:f2_zstd_workspace_size /EXPORT:f2_zstd_decode"
)
$buildCommands | Set-Content -Encoding OEM -LiteralPath $batch
& $env:ComSpec /d /c $batch
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_core.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_linux738.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_lz4.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_compression.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_zstd.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_clusters.py" $dll
exit $LASTEXITCODE
