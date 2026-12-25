# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([switch]$Analyze)
$ErrorActionPreference = 'Stop'

$native = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$project = (Resolve-Path -LiteralPath (Join-Path $native '..')).Path
& (Join-Path $native 'Build.ps1') -CompileOnly -Analyze:$Analyze

. (Join-Path $native 'WindowsKit.ps1')
$query = "$project\.lab\native_obj\query.obj"
$ea = "$project\.lab\native_obj\ea.obj"
$pathObject = "$project\.lab\native_obj\path.obj"
$hardlinkObject = "$project\.lab\native_obj\hardlink.obj"
$unicodeObject = "$project\.lab\native_obj\f2unicode.obj"
$blocksObject = "$project\.lab\native_obj\blocks.obj"
$contentsObject = "$project\.lab\native_obj\contents.obj"
$pendingObject = "$project\.lab\native_obj\pending.obj"
$work = (New-Item -ItemType Directory -Force -Path "$project\.lab\fsd_query").FullName
$exe = "$work\query-tests.exe"
$source = Join-Path $PSScriptRoot 'query_harness.c'
Invoke-F2KitBuild -DriverKit -Action {
    param($tools)
    $opts = @(
        '/nologo','/std:c17','/utf-8','/W4','/WX','/O2','/GS','/MT',
        '/D_AMD64_','/DAMD64','/D_WIN32_WINNT=0x0A00',$tools.Ntddi,
        "/I$($tools.Include)\km","/I$native",
        "/Fo$work\query-tests.obj","/Fe$exe",$source,$query,$ea,$pathObject,$hardlinkObject,$unicodeObject,$blocksObject,$contentsObject,$pendingObject,
        '/link','/guard:cf','ntdll.lib'
    )
    Invoke-F2BuildTool $tools.Compiler $opts
    Invoke-F2BuildTool $exe @()
}
