# SPDX-License-Identifier: GPL-3.0-only
# Hold one file handle open while the host detaches the disposable --sample
# VHD. Run Reattach after reconnecting that VHD to the same test guest.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Watch','Reattach')][string]$Phase,
    [string]$Letter = 'T',
    [ValidateRange(10,100)][int]$WaitSeconds = 100
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

function Get-RemovalErrorCode([Exception]$Exception) {
    $cause = $Exception.GetBaseException()
    $code = $cause.HResult -band 0xffff
    # Win32 errors: bad unit, not ready (also volume dismounted), device
    # missing, file invalid, media changed/absent, I/O device error,
    # device disconnected or removed. Generic handle/access errors fail.
    if ($cause -isnot [IO.IOException] -or
        (($cause.HResult -shr 16) -band 0xffff) -ne 0x8007 -or
        $code -notin 20,21,55,433,1006,1110,1112,1117,1167,1617) {
        throw $Exception
    }
    return $code
}

$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the read-only 247-file sample volume.'
}
$path = $mount.Root + 'folder\large.bin'
$expectedLength = 13 * 1024 * 1024
$expectedHash = '327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291'
$stream = [IO.FileStream]::new($path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
    [IO.FileShare]::Read, 1, [IO.FileOptions]::RandomAccess)
try {
    if ($stream.Length -ne $expectedLength) { throw 'Unexpected large.bin length.' }
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        if ($Phase -eq 'Watch') {
            # Keep bytes verified against the fixture hash to check each read
            # on the original handle up to the point of removal.
            $reference = [byte[]]::new($expectedLength)
            $offset = 0
            while ($offset -lt $reference.Length) {
                $count = [Math]::Min(65536, $reference.Length - $offset)
                $received = $stream.Read($reference, $offset, $count)
                if ($received -eq 0) { throw 'Unexpected end of large.bin before removal.' }
                $offset += $received
            }
            $digest = $sha.ComputeHash($reference)
        } else {
            $digest = $sha.ComputeHash($stream)
        }
        $hash = [BitConverter]::ToString($digest).Replace('-', '').ToLowerInvariant()
        if ($hash -cne $expectedHash) { throw 'SHA256 mismatch for large.bin.' }
    } finally {
        $sha.Dispose()
    }

    if ($Phase -eq 'Reattach') {
        "PASS Reattach $path $expectedLength bytes SHA256=$hash"
        return
    }

    $buffer = [byte[]]::new(4096)
    $offset = 0
    $successfulReads = 0
    $removalError = 0
    $null = $stream.Seek(0, [IO.SeekOrigin]::Begin)
    "READY TO DETACH $path $expectedLength bytes SHA256=$hash"
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while ($watch.Elapsed.TotalSeconds -lt $WaitSeconds) {
        try {
            $received = $stream.Read($buffer, 0, $buffer.Length)
        } catch {
            $removalError = Get-RemovalErrorCode $_.Exception
            break
        }
        if ($received -eq 0 -or $received -gt ($reference.Length - $offset) -or
            [BitConverter]::ToString($buffer, 0, $received) -cne
            [BitConverter]::ToString($reference, $offset, $received)) {
            throw "Invalid read at large.bin offset $offset before removal was reported."
        }
        $offset += $received
        $successfulReads++
        Start-Sleep -Milliseconds 200
    }
    if (!$removalError) { throw "No removal error within $WaitSeconds seconds." }
    if (!$successfulReads) { throw 'Removal occurred before a read in the watch loop completed.' }
    "Removal read failed with Win32 $removalError after $successfulReads verified reads"

    # Retry reads on the exact same open handle. Each must fail with a
    # storage error and never return bytes or end-of-file.
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        Start-Sleep -Milliseconds 250
        $errorCode = 0
        try {
            $received = $stream.Read($buffer, 0, $buffer.Length)
        } catch {
            $errorCode = Get-RemovalErrorCode $_.Exception
        }
        if (!$errorCode) { throw "Stale handle read $attempt unexpectedly returned $received bytes." }
        "Stale handle read $attempt failed with Win32 $errorCode"
    }
} finally {
    $stream.Dispose()
}

# Confirm that the same sample disk no longer enumerates after the handle
# was closed. A read error while the disk is still present is insufficient.
$diskId = [guid]'3efb2aea-86ba-4dfa-8d96-79820e817e64'
$gone = [Diagnostics.Stopwatch]::StartNew()
do {
    $present = @(Get-Disk | Where-Object { $_.PartitionStyle -eq 'GPT' -and $_.Guid -and [guid]$_.Guid -eq $diskId })
    if ($present.Count -eq 0) {
        'PASS Watch sample disk absent after stale handle failed three times'
        return
    }
    Start-Sleep -Milliseconds 250
} while ($gone.Elapsed.TotalSeconds -lt 5)
throw 'The sample disk still enumerates after the read errors.'
