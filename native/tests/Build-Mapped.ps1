# SPDX-License-Identifier: GPL-3.0-only
# Build on the host. Run the resulting probe only via Test-GuestMapped.ps1 in the VM.
[CmdletBinding()]
param([string]$VisualStudioPath)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\WindowsKit.ps1')
$work = (New-Item -Force -ItemType Directory -Path "$PSScriptRoot\..\..\.lab\native_tests").FullName
Invoke-F2KitBuild -VisualStudioPath $VisualStudioPath -Action {
    param($tools)
    Invoke-F2BuildTool $tools.Compiler @(
        '/nologo','/std:c17','/utf-8','/W4','/WX','/O2','/MT','/guard:cf',
        '/D_WIN32_WINNT=0x0A00',$tools.Ntddi,"$PSScriptRoot\mapped.c",
        "/Fo$work\mapped.obj","/Fe$work\mapped.exe",'/link','/guard:cf','bcrypt.lib'
    )
}
Get-FileHash -LiteralPath "$work\mapped.exe"
