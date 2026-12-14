[CmdletBinding()]
param([switch]$Analyze)
$ErrorActionPreference = 'Stop'

$native = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$project = (Resolve-Path -LiteralPath (Join-Path $native '..')).Path
& (Join-Path $native 'Build.ps1') -CompileOnly -Analyze:$Analyze

$kit = '10.0.26100.0'
$kitRoot = "$project\.lab\wdk\files\c\Include\$kit"
$query = "$project\.lab\native_obj\query.obj"
$work = (New-Item -ItemType Directory -Force -Path "$project\.lab\fsd_query").FullName
$exe = "$work\query-tests.exe"
$source = Join-Path $PSScriptRoot 'query_harness.c'
$locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $locator -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC x64 tools are required.' }
$vc = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$envLines = & $env:ComSpec /d /c ('call "' + $vc + '" ' + $kit + ' >nul && set')
if ($LASTEXITCODE) { throw "MSVC or Windows SDK $kit is missing." }

$previous = @{}
foreach ($line in $envLines) {
    if ($line -match '^(Path|INCLUDE|LIB|LIBPATH|WindowsSdkDir)=(.*)$') {
        $previous[$Matches[1]] = [Environment]::GetEnvironmentVariable($Matches[1])
        [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2])
    }
}
try {
    $opts = @(
        '/nologo','/std:c17','/utf-8','/W4','/WX','/O2','/GS','/MT',
        '/D_AMD64_','/DAMD64','/D_WIN32_WINNT=0x0A00','/DNTDDI_VERSION=0x0A000010',
        "/I$kitRoot\km","/I$native",
        "/Fo$work\query-tests.obj","/Fe$exe",$source,$query,
        '/link','/guard:cf','ntdll.lib'
    )
    & cl.exe @opts
    if ($LASTEXITCODE -ne 0) { throw "Query harness build failed with exit code $LASTEXITCODE." }
    & $exe
    if ($LASTEXITCODE -ne 0) { throw "Query harness failed with exit code $LASTEXITCODE." }
} finally {
    foreach ($key in $previous.Keys) { [Environment]::SetEnvironmentVariable($key, $previous[$key]) }
}
