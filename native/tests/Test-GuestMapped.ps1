# SPDX-License-Identifier: GPL-3.0-only
# Stage mapped.exe, Test-GuestMount.ps1 and the fixture manifests alongside this script.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Clusters','Lzo','Combined','CombinedCorrupt')][string]$Layout,
    [Parameter(Mandatory)][string]$Letter
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = @{}
$mode[$Layout] = $true
$volume = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
$labels = @{Clusters='F2FS-CLUSTER'; Lzo='F2FS-LZO'; Combined='F2FS-WIDE'; CombinedCorrupt='F2FS-WIDE'}
if ($volume.Label -cne $labels[$Layout] -or !$volume.PartitionReadOnly -or $volume.WriteOpenDeniedWin32 -notin 5,19) {
    throw 'Expected the selected read-only compression fixture.'
}

$files = [ordered]@{}
if ($Layout -eq 'Clusters') {
    $manifest = Get-Content -LiteralPath "$PSScriptRoot\cluster-7.3.8-expected.json" -Raw | ConvertFrom-Json
    foreach ($entry in $manifest.PSObject.Properties) {
        if ($entry.Name -cmatch '^(?:lz4(?:hc)?-[0-9]+\.cmp|zstd-[0-9]+\.cmp|deep\.lz4)$') {
            $files.Add($entry.Name, $entry.Value.sha256)
        }
    }
    if ($files.Count -ne 15) { throw 'Incomplete cluster manifest.' }
} else {
    # The combined and wide fixtures have identical logical file contents.
    $fixture = if ($Layout -eq 'Lzo') { 'lzo' } else { 'wide' }
    foreach ($line in Get-Content -LiteralPath "$PSScriptRoot\$fixture-7.3.8.txt") {
        if ($line -cmatch '^([a-f0-9]{64})  ([a-z0-9-]+\.cmp)$') {
            $files.Add($Matches[2], $Matches[1])
        }
    }
    if ($files.Count -ne 5) { throw 'Incomplete file hashes.' }
}
$probe = Join-Path $PSScriptRoot 'mapped.exe'
if ($Layout -eq 'CombinedCorrupt') {
    # Check an unaffected compressed file on the same volume after the expected fault.
    if (!$files.Contains('lz4.cmp') -or !$files.Contains('lzo.cmp')) { throw 'Missing control file.' }
    $files = [ordered]@{'lz4.cmp'='corrupt'; 'lzo.cmp'=$files['lzo.cmp']}
}
foreach ($file in $files.GetEnumerator()) {
    $expectFault = $Layout -eq 'CombinedCorrupt' -and $file.Key -ceq 'lz4.cmp'
    if (!$expectFault -and $file.Value -cnotmatch '^[0-9a-f]{64}$') { throw 'Invalid file hash.' }
    & $probe (Join-Path $volume.Root $file.Key) $file.Value
    if ($LASTEXITCODE) { throw "Mapping failed for $($file.Key), exit $LASTEXITCODE" }
}
"PASS $Layout mapped reads after handle close, write denial, $($files.Count) files."
