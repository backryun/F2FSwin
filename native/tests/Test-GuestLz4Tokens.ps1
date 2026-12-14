# SPDX-License-Identifier: GPL-3.0-only
# Read only from the dedicated --bad-lz4-tokens volume.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][string]$Manifest,
    [string]$Letter = 'Q'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -BadLz4Tokens
if (!$mount.PartitionReadOnly -or $mount.Label -cne 'F2FS-CLUSTER') { throw 'Unexpected LZ4 test volume.' }
$expected = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
"Negative test $($mount.Root) $($mount.PartitionGuid), write open denied Win32 $($mount.WriteOpenDeniedWin32)"
$cases = [ordered]@{
    'lz4hc-9.cmp' = 'zero match offset'
    'lz4hc-16.cmp' = 'nonzero final token nibble'
}
$intact = 'lz4hc-12.cmp'
$buffer = [byte[]]::new(4096)
foreach ($name in $cases.Keys) {
    $file = [IO.File]::OpenRead($mount.Root + $name)
    try {
        if ($file.Length -ne $expected.$name.size) { throw "Unexpected file length for $name." }
        foreach ($offset in 0,8192) {
            $file.Position = $offset
            $code = 0
            try {
                $null = $file.Read($buffer, 0, $buffer.Length)
            } catch {
                $code = $_.Exception.GetBaseException().HResult -band 65535
                if ($code -ne 1392) { throw }
            }
            if ($code -ne 1392) { throw "Expected Win32 1392, got $code for $name at $offset." }
            $hash = Get-FileHash -LiteralPath ($mount.Root + $intact) -Algorithm SHA256
            if ($hash.Hash -ne $expected.$intact.sha256) { throw 'Intact LZ4HC file hash mismatch.' }
        }
        "PASS $name ($($cases[$name])) returned Win32 1392 twice, intact LZ4HC SHA256 matched after both"
    } finally {
        $file.Dispose()
    }
}
