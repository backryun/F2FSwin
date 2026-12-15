# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$Conflict)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
if ($Conflict) {
    & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -ReplayConflict
    return
}
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Replay
if ($mount.Label -cne 'F2FS-REPLAY' -or !$mount.PartitionReadOnly -or
    $mount.WriteOpenDeniedWin32 -notin 5,19) { throw 'Unexpected replay volume or write access.' }

# Full SHA-256 for the five small files. Sample the two large sparse
# files at the exact logical blocks checked by the Linux guest.
$new = 'e8878ce8503031612320f6ed36429ff8ccdf2ebb142db53678735d83817c2ac4'
$expected = @{
    'sub\extra.txt' = @(9, $new)
    'sub\replace.txt' = @(9, $new)
    'sub\renamed.txt' = @(9, 'd8894974bde23fc30b671ea014eaf400bf50f7355f6ff85995959f0f2b5fdea0')
    'packed.zst' = @(65536, 'dcb3cceeb89595b15abac3233c5871a9dc8d5e4af56443c0c5085386c9b50439')
    'loop.bin' = @(4096, 'a3c255caf361412ed2cd90ecff6437ed02630ad54940e9024642e13cfc104c52')
}
$sparse = @{'large.bin' = @(4100, 2300100); 'fresh.bin' = @(3100, 2350100)}
foreach ($round in 1,2) {
    $names = @(Get-ChildItem -LiteralPath $mount.Root -File -Recurse -Force |
        ForEach-Object { $_.FullName.Substring($mount.Root.Length) })
    if (Compare-Object -ReferenceObject (@($expected.Keys) + @($sparse.Keys)) -DifferenceObject $names -CaseSensitive) {
        throw "Directory mismatch on enumeration $round"
    }
}
foreach ($name in $expected.Keys) {
    $path = Join-Path $mount.Root $name
    if ((Get-Item -LiteralPath $path).Length -ne $expected[$name][0] -or
        (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected[$name][1]) {
        throw "Size or SHA-256 mismatch for $name"
    }
}
$hole = 'ad7facb2586fc6e966c004d7d1d16b024f5805ff7cb47c7a85dabd8b48892ca7'
$first = 'e64859daf090ac2e4ec5551ed2ef9761f2dbf9925976db573023df9ac0c59591'
$eof = 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'
$sha = [Security.Cryptography.SHA256]::Create()
try {
    foreach ($name in $sparse.Keys) {
        $stream = [IO.File]::OpenRead((Join-Path $mount.Root $name))
        try {
            $last = $sparse[$name][1]
            if ($stream.Length -ne 4096L * $last + 9) { throw "Unexpected length for $name" }
            foreach ($index in 3100,4100,2300100,2350100) {
                $digest = if ($index -eq $sparse[$name][0]) { $first } elseif ($index -eq $last) { $new }
                    elseif ($index -gt $last) { $eof } else { $hole }
                $null = $stream.Seek(4096L * $index, [IO.SeekOrigin]::Begin)
                $data = New-Object byte[] 4096
                $bytes = $stream.Read($data, 0, $data.Length)
                $hash = [BitConverter]::ToString($sha.ComputeHash($data, 0, $bytes)).Replace('-', '')
                if ($hash -ne $digest) { throw "Sparse mismatch for $name at $index" }
            }
        } finally { $stream.Dispose() }
    }
} finally { $sha.Dispose() }
'PASS replay: 7 sizes, 5 whole files, 8 sparse samples, 2 listings, write denial.'
