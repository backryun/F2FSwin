# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding(DefaultParameterSetName='Links')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [Parameter(ParameterSetName='Packed')][switch]$PackedSsa,
    [Parameter(ParameterSetName='Casefold')][switch]$Casefold
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = if ($PackedSsa) { @{PackedSsa=$true} } elseif ($Casefold) { @{Casefold=$true} } else { @{Links=$true} }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Wrong volume.' }
$tool = Join-Path $PSScriptRoot 'Get-F2FSwinStat.ps1'
if (!(Test-Path -LiteralPath $tool)) { $tool = Join-Path $PSScriptRoot '..\Get-F2FSwinStat.ps1' }
$root = $mount.Root
function Assert-LinuxStat($item, $kind, $modeBits, $sensitive) {
    if ($item.Type -cne $kind -or $item.Uid -ne 0 -or $item.Gid -ne 0 -or $item.Mode -cne $modeBits -or
        $item.CaseSensitiveDirectory -ne $sensitive -or !$item.Links -or !$item.Inode) {
        throw "Unexpected inode $item"
    }
}
Assert-LinuxStat (& $tool $root) Directory '040755' $true
if ($PackedSsa) {
    Assert-LinuxStat (& $tool ($root+'bulk.bin')) File '100777' $false
    Assert-LinuxStat (& $tool ($root+'sub')) Directory '040777' $true
} elseif ($Casefold) {
    Assert-LinuxStat (& $tool ($root+'folded')) Directory '040755' $false
    Assert-LinuxStat (& $tool ($root+'plain')) Directory '040755' $true
} else {
    $files = @('data.bin','alias.bin','sub\hard.bin','rel') | ForEach-Object { $root + $_ } | & $tool
    if ($files.Count -ne 4) { throw 'Incomplete pipeline results.' }
    foreach ($item in $files) {
        Assert-LinuxStat $item File '100644' $false
        if ($item.Inode -ne 4 -or $item.Links -ne 3) { throw 'Wrong file identity.' }
    }
    $link = & $tool ($root+'rel') -NoFollow
    Assert-LinuxStat $link SymbolicLink '120777' $false
    if ($link.Inode -ne 6) { throw 'Wrong link identity.' }
    Assert-LinuxStat (& $tool ($root+'dirlink') -NoFollow) SymbolicLink '120777' $false
    Assert-LinuxStat (& $tool ($root+'dangling') -NoFollow) SymbolicLink '120777' $false
    Assert-LinuxStat (Get-Item -LiteralPath ($root+'sub') | & $tool) Directory '040755' $true
}
"PASS $($mount.Label) Linux owner, group, mode, case sensitivity and inode identity."
