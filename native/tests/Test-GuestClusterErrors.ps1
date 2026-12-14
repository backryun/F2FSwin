# SPDX-License-Identifier: GPL-3.0-only
# Dedicated, read-only --bad-clusters disk. Never write or change a source file.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [Parameter(Mandatory)][string]$Manifest, [string]$Letter = 'P')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$m = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -BadClusters
if (!$m.PartitionReadOnly -or $m.Label -cne 'F2FS-CLUSTER') { throw 'Unexpected negative test volume.' }
$expected = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
"Negative test $($m.Root) $($m.PartitionGuid), write open denied Win32 $($m.WriteOpenDeniedWin32)"
foreach ($name in 'lz4hc-12.cmp','zstd-5.cmp','zstd-8.cmp') {
    $source = $m.Root + $name
    $f = [IO.File]::OpenRead($source)
    try {
        if ($f.Length -ne $expected.$name.size) { throw 'Unexpected file length.' }
        foreach ($offset in 0,8192) {
            $f.Position = $offset
            $code = 0
            try {
                $null = $f.Read([byte[]]::new(4096), 0, 4096)
            } catch {
                $code = $_.Exception.GetBaseException().HResult -band 65535
            }
            if ($code -ne 1392) { throw "Expected Win32 1392, got $code for $name at $offset" }
            # Force a successful different decode between the two attempts.
            $good = $m.Root + 'zstd-2.cmp'
            if ((Get-FileHash -LiteralPath $good).Hash -ne $expected.'zstd-2.cmp'.sha256) {
                throw 'Intact Zstd file changed or unreadable.'
            }
        }
        "PASS $name rejected twice with 1392, intact Zstd SHA256 matched after both"
    } finally { $f.Dispose() }
}
'PASS LZ4HC CRC, Zstd frame magic without cluster checksum, Zstd length'
