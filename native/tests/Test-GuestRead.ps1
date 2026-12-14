# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Root,
    [Parameter(Mandatory)][string]$Manifest
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

# Keep Win32 volume-GUID paths in the Win32 namespace across PowerShell editions.
function Resolve-NativePath {
    param([string]$Path)
    if ($Path.StartsWith('\\?\', [StringComparison]::Ordinal)) {
        return $Path
    }
    return $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
}

function Join-ExactManifestPath {
    param([string]$RelativePath)
    $directory = $fixtureRoot
    foreach ($component in $RelativePath.Split('/')) {
        if ([string]::IsNullOrEmpty($component) -or $component -in '.', '..' -or
            $component.IndexOfAny([IO.Path]::GetInvalidFileNameChars()) -ge 0) {
            throw "Invalid relative path in manifest '$RelativePath'."
        }

        $matching = $null
        foreach ($entry in [IO.Directory]::EnumerateFileSystemEntries($directory)) {
            if ([IO.Path]::GetFileName($entry).Equals($component, [StringComparison]::Ordinal)) {
                $matching = $entry
                break
            }
        }
        if ($null -eq $matching) {
            throw "Missing entry with exact expected spelling '$RelativePath'."
        }
        $directory = $matching
    }
    return $directory
}

function Assert-SparseRange {
    param(
        [IO.FileStream]$Stream,
        [long]$Offset,
        [byte[]]$Expected
    )
    $null = $Stream.Seek($Offset, [IO.SeekOrigin]::Begin)
    $bytes = [byte[]]::new($Expected.Length)
    $received = 0
    while ($received -lt $bytes.Length) {
        $count = $Stream.Read($bytes, $received, $bytes.Length - $received)
        if ($count -eq 0) {
            throw "Unexpected EOF in sparse.bin at offset $($Offset + $received)."
        }
        $received += $count
    }
    if ([BitConverter]::ToString($bytes) -ne [BitConverter]::ToString($Expected)) {
        throw "Wrong sparse.bin contents at offset $Offset."
    }
    return [pscustomobject]@{ Offset = $Offset; Length = $bytes.Length }
}

$fixtureRoot = Resolve-NativePath -Path $Root
if (-not [IO.Directory]::Exists($fixtureRoot)) {
    throw "Fixture root '$fixtureRoot' is not an accessible directory."
}
$manifestPath = Resolve-NativePath -Path $Manifest
$utf8 = [Text.UTF8Encoding]::new($false, $true)
$json = $utf8.GetString([IO.File]::ReadAllBytes($manifestPath)).TrimStart([char]0xFEFF)
$expected = ConvertFrom-Json -InputObject $json
$files = @($expected.PSObject.Properties)
if ($files.Count -ne 7) {
    throw "Expected a Linux 7.3.8 fixture manifest with seven file entries, got $($files.Count)."
}

$sha256 = [Security.Cryptography.SHA256]::Create()
try {
    $verifiedFiles = foreach ($file in $files) {
        $name = $file.Name
        $reference = $file.Value
        if ($null -eq $reference -or $reference.size -isnot [ValueType] -or
            $reference.size -lt 0 -or $reference.sha256 -cnotmatch '^[0-9a-fA-F]{64}$') {
            throw "Invalid size or SHA-256 in manifest entry '$name'."
        }

        $path = Join-ExactManifestPath -RelativePath $name
        $stream = [IO.FileStream]::new($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        try {
            if ($stream.Length -ne [long]$reference.size) {
                throw "Wrong length for '$name'. Expected $($reference.size), read $($stream.Length)."
            }
            $actual = [BitConverter]::ToString($sha256.ComputeHash($stream)).Replace('-', '').ToLowerInvariant()
            if (-not $actual.Equals($reference.sha256, [StringComparison]::OrdinalIgnoreCase)) {
                throw "Wrong SHA-256 for '$name'. Expected $($reference.sha256), read $actual."
            }
            [pscustomobject]@{ Path = $name; Length = $stream.Length; Sha256 = $actual }
        }
        finally {
            $stream.Dispose()
        }
    }
}
finally {
    $sha256.Dispose()
}

$sparsePath = Join-ExactManifestPath -RelativePath 'sparse.bin'
$sparse = [IO.FileStream]::new($sparsePath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
try {
    $sparseLength = $sparse.Length
    if ($sparseLength -ne 5368709274L) {
        throw "Wrong sparse.bin length. Expected 5368709274, read $sparseLength."
    }
    $start = [Text.Encoding]::ASCII.GetBytes('F2FS sparse start' + [char]10)
    $tail = [Text.Encoding]::ASCII.GetBytes('F2FS sparse tail beyond 5 GiB!' + [char]10)
    $ranges = @(
        Assert-SparseRange -Stream $sparse -Offset 0 -Expected $start
        Assert-SparseRange -Stream $sparse -Offset 4294967294L -Expected ([byte[]]::new(32))
        Assert-SparseRange -Stream $sparse -Offset ($sparseLength - $tail.Length) -Expected $tail
    )
}
finally {
    $sparse.Dispose()
}

[pscustomobject]@{
    Root = $fixtureRoot
    FilesVerified = $verifiedFiles.Count
    Files = @($verifiedFiles)
    SparseLength = $sparseLength
    SparseRanges = $ranges
}
