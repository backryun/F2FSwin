# SPDX-License-Identifier: GPL-3.0-only
# Run only in the test VM with the separate --inode-errors disk.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'E')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -InodeErrors
if ($mount.FileSystem -cne 'F2FS' -or !$mount.PartitionReadOnly) { throw 'Unexpected inode error volume.' }
$root = $mount.Root
$epoch = [DateTime]::new(1970,1,1,0,0,0,[DateTimeKind]::Utc)
$corrupt = 1392 # ERROR_FILE_CORRUPT
function Confirm-Damaged([IO.FileSystemInfo]$Item, [bool]$Directory) {
    if ([bool]($Item.Attributes -band [IO.FileAttributes]::Directory) -ne $Directory -or
        $Item.LastWriteTimeUtc -ne $epoch -or (!$Directory -and $Item.Length -ne 0)) {
        throw "Unexpected metadata for $($Item.Name)."
    }
}
function Confirm-Rejected([scriptblock]$Action, [string]$Name) {
    $code = 0
    try { $null = & $Action } catch { $code = $_.Exception.GetBaseException().HResult -band 65535 }
    if ($code -ne $corrupt) { throw "$Name expected Win32 $corrupt, got $code." }
}
foreach ($pass in 1,2) {
    $items = @([IO.DirectoryInfo]::new($root).GetFileSystemInfos())
    if (($items.Name -join '|') -cne 'crowded|empty.txt|folder|hello.txt') {
        throw "Wrong root listing: $($items.Name -join ', ')"
    }
    Confirm-Damaged $items[2] $true

    $files = @([IO.DirectoryInfo]::new($root + 'crowded').GetFiles())
    if ($files.Count -ne 240 -or @($files.Name | Sort-Object -Unique).Count -ne 240) {
        throw "Wrong crowded count $($files.Count)."
    }
    $bad = @($files | Where-Object Length -eq 0)
    if ($bad.Count -ne 1 -or $bad[0].Name -cne 'entry-120.txt') { throw 'Wrong damaged entry.' }
    Confirm-Damaged $bad[0] $false
    foreach ($file in $files) {
        if ($file.Name -ceq 'entry-120.txt') { continue }
        $text = 'Crowded directory entry ' + [int]$file.Name.Substring(6,3) + "`n"
        if ($file.Length -ne $text.Length -or [IO.File]::ReadAllText($file.FullName) -cne $text) {
            throw "Wrong contents of $($file.Name)."
        }
    }
    if ([IO.Directory]::GetFiles($root + 'crowded', 'entry-12?.txt').Count -ne 10) { throw 'Wrong filtered listing.' }

    # The placeholder never makes the inode usable.
    Confirm-Rejected { [IO.File]::OpenRead($root + 'crowded\entry-120.txt').Dispose() } 'entry-120.txt'
    Confirm-Rejected { [IO.Directory]::GetFileSystemEntries($root + 'folder') } 'folder'
    "PASS pass $pass, 4 root entries and 240 names past damaged inodes, 239 contents, both opens Win32 $corrupt"
}
