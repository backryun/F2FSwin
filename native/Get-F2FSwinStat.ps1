# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
Reads numeric Linux owner, group and mode from an F2FSwin file or directory.
.EXAMPLE
.\Get-F2FSwinStat.ps1 -LiteralPath 'T:\data.bin', 'T:\sub'
.EXAMPLE
.\Get-F2FSwinStat.ps1 -LiteralPath 'T:\rel' -NoFollow
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position=0, ValueFromPipeline, ValueFromPipelineByPropertyName)]
    [Alias('FullName')][string[]]$LiteralPath,
    [switch]$NoFollow
)
begin {
    Set-StrictMode -Version 2
    if (-not ('F2FSwin.Drive' -as [type])) {
        Add-Type -LiteralPath "$PSScriptRoot\F2FSwinDrive.cs" -ErrorAction Stop
    }
}
process {
    foreach ($item in $LiteralPath) {
        $path = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($item)
        if ($path -notmatch '^[A-Za-z]:\\') { throw 'Specify a local drive path.' }
        $stat = [F2FSwin.Drive]::Stat($path, $NoFollow.IsPresent)
        $kind = switch ($stat.Mode -band 0xf000) {
            0x8000 { 'File' }
            0x4000 { 'Directory' }
            0xa000 { 'SymbolicLink' }
            default { throw 'Unexpected Linux file type.' }
        }
        [pscustomobject]@{
            Path = $path
            Type = $kind
            Inode = $stat.Inode
            Links = $stat.Links
            Uid = $stat.Uid
            Gid = $stat.Gid
            Mode = [Convert]::ToString([int]$stat.Mode, 8).PadLeft(6, '0')
            CaseSensitiveDirectory = [bool]($stat.Flags -band 0x10)
        }
    }
}
