# SPDX-License-Identifier: GPL-3.0-only
# Only run against the disposable, separately identified --lz4-bad-headers copy.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'M')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$m = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Lz4BadHeaders
if (!$m.PartitionReadOnly -or $m.Label -cne 'F2FS-LZ4') { throw 'Unexpected error-test volume.' }
"Test copy $($m.Root) $($m.PartitionGuid), write open denied Win32 $($m.WriteOpenDeniedWin32)"
$sha = [Security.Cryptography.SHA256]::Create()
$stream = [IO.File]::OpenRead($m.Root + 'mixed.lz4')
try {
    if ($stream.Length -ne 66339) { throw 'Unexpected mixed.lz4 size.' }
    foreach ($index in 0,1,2,3) {
        $buffer = [byte[]]::new(4096)
        $stream.Position = $index * 16384
        $errorCode = 0
        $count = 0
        try {
            $count = $stream.Read($buffer, 0, $buffer.Length)
        } catch {
            $errorCode = $_.Exception.GetBaseException().HResult -band 65535
        }
        if ($index -in 0,2) {
            if ($errorCode -ne 1392 -or $count -ne 0) {
                throw "Expected ERROR_FILE_CORRUPT in cluster $index, got Win32 $errorCode and count $count."
            }
            $reason = if ($index -eq 0) { 'CRC' } else { 'length' }
            "PASS cluster $index bad $reason rejected with Win32 $errorCode"
        } else {
            $expected = if ($index -eq 1) {
                'aece836db09a0cea275c85b6346fc7e6c5d6237c89a56edb0b06030534749243'
            } else {
                '2c4025adc39828ac229876d56a8a9c1c6d34cc7c22ee18f241e91884bfd67833'
            }
            $digest = [BitConverter]::ToString($sha.ComputeHash($buffer)).Replace('-', '')
            if ($errorCode -or $count -ne $buffer.Length -or $digest -ne $expected) {
                throw "Wrong intact range after error, cluster $index, Win32 $errorCode."
            }
            "PASS cluster $index 4096 intact bytes on same handle, SHA256 matched"
        }
    }
} finally {
    $stream.Dispose()
    $sha.Dispose()
}
'PASS independent LZ4 header checks'
