# SPDX-License-Identifier: GPL-3.0-only
# Test only known read-only Linux 7.3.8 compression fixtures in a Hyper-V guest.
[CmdletBinding(DefaultParameterSetName='Standard')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][string]$Manifest,
    [Parameter(ParameterSetName='Clusters')][switch]$Clusters,
    [Parameter(ParameterSetName='Zstd160')][switch]$Zstd160,
    [Parameter(ParameterSetName='ZeroSlots')][switch]$ZeroSlots,
    [string]$Letter = 'L'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$names = @('deep.lz4', 'mixed.lz4', 'unchecked.lz4', 'tiny.txt')
$label = 'F2FS-LZ4'
$fullSet = $Clusters -or $Zstd160
if ($fullSet) {
    $label = 'F2FS-CLUSTER'
    $names = @('tiny.txt', 'deep.lz4', 'lz4hc-3.cmp', 'lz4hc-9.cmp', 'lz4hc-12.cmp', 'lz4hc-16.cmp',
               'zstd-2.cmp', 'zstd-5.cmp', 'zstd-8.cmp') + @(2..8 | ForEach-Object { "lz4-$_.cmp" })
} elseif ($ZeroSlots) {
    $label = 'F2FS-CLUSTER'
    $names = @('tiny.txt', 'zero-slots.cmp')
}
$expected = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
if (@($expected.PSObject.Properties).Count -ne $names.Count) { throw 'Wrong manifest.' }
foreach ($name in $names) {
    if ($expected.$name.sha256 -notmatch '^[0-9a-f]{64}$' -or $expected.$name.size -lt 1 -or
        $expected.$name.size -gt 13MB) { throw 'Unexpected test file.' }
}
$mode = switch ($PSCmdlet.ParameterSetName) {
    'Clusters' { @{Clusters=$true} }
    'Zstd160' { @{Zstd160=$true} }
    'ZeroSlots' { @{ZeroSlots=$true} }
    default { @{Lz4=$true} }
}
$m = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$m.PartitionReadOnly -or $m.Label -cne $label) { throw 'Unexpected volume.' }
"Mounted $($m.Root) $($m.Label), write open denied Win32 $($m.WriteOpenDeniedWin32)"
$folder = Join-Path $env:ProgramFiles 'F2FSwinLab'
if (!(Test-Path -LiteralPath $folder -PathType Container) -or
    ((Get-Item -LiteralPath $folder).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'Expected the guest driver staging directory.'
}
$seeks = 0
foreach ($name in $names) {
    $source = $m.Root + $name
    $hash = $expected.$name.sha256
    $size = [long]$expected.$name.size
    if ([IO.FileInfo]::new($source).Length -ne $size -or
        (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne $hash) {
        throw "F2FS file size or hash mismatch: $name"
    }
    $target = Join-Path $folder ('lz4-' + [guid]::NewGuid().ToString('N') + '.tmp')
    [IO.File]::Copy($source, $target, $false)
    if ((Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash -ne $hash) {
        throw "Copy hash mismatch: $name"
    }
    # Use a second file handle and non-sequential reads across node and cluster boundaries.
    $ranges = @([long]($size - 1), 0)
    if ($name -eq 'mixed.lz4') { $ranges += @(65523, 16371, 49139, 32755, 4091, 36861) }
    if ($name -eq 'deep.lz4') {
        $edges = if ($fullSet) { @(2304, 768, 3072, 1536) } else { @(2896, 864, 1880) }
        $ranges += $edges | ForEach-Object { $_ * 4096 - 11 }
    }
    if (($fullSet -or $ZeroSlots) -and $size -ge 16384) {
        $ranges += @([long]($size / 2), 4095, 16373)
        if ($name -in 'lz4-5.cmp','lz4-8.cmp','zstd-8.cmp') {
            $cluster = if ($name -eq 'lz4-5.cmp') { 131072 } else { 1048576 }
            $ranges += @(3,1,2) | ForEach-Object { $_ * $cluster - 31 }
        }
    }
    $f = [IO.File]::OpenRead($source)
    try {
        $copy = [IO.File]::OpenRead($target)
        try {
            foreach ($pos in $ranges) {
                $f.Position = $copy.Position = $pos
                $a = [byte[]]::new(193)
                $b = [byte[]]::new(193)
                $count = $f.Read($a, 0, 193)
                if ($count -ne [Math]::Min([long]193, [long]($size - $pos)) -or
                    $copy.Read($b, 0, 193) -ne $count -or
                    [Convert]::ToBase64String($a) -cne [Convert]::ToBase64String($b)) {
                    throw "Seek mismatch at $name offset $pos"
                }
            }
        } finally { $copy.Dispose() }
    } finally { $f.Dispose() }
    # File.Copy propagates FILE_ATTRIBUTE_READONLY to the NTFS copy.
    # Only remove this run's verified local copy. Never alter the source.
    $local = Get-Item -LiteralPath $target -Force
    if ($local.DirectoryName -ne $folder -or $local.Name -notmatch '^lz4-[0-9a-f]{32}\.tmp$' -or
        ($local.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash -ne $hash) {
        throw 'Unverified copy, leaving it in place.'
    }
    Remove-Item -LiteralPath $target -Force
    $seeks += $ranges.Count
    "PASS $name $size bytes, source and copy SHA256, $($ranges.Count) seek reads"
}
"PASS $label $($names.Count) file pairs, $seeks seek reads"
