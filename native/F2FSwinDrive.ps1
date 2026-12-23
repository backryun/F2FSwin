# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding(DefaultParameterSetName = 'Connect')]
param(
    [Parameter(Mandatory, ParameterSetName = 'List')][switch]$List,
    [Parameter(Mandatory, ParameterSetName = 'Info')][switch]$Info,
    [Parameter(Mandatory, ParameterSetName = 'Info')]
    [Parameter(Mandatory, ParameterSetName = 'Connect')][guid]$PartitionId,
    [Parameter(Mandatory, ParameterSetName = 'Connect')][ValidatePattern('^[a-zA-Z]$')][string]$Letter,
    [Parameter(ParameterSetName = 'Connect')][scriptblock]$Action
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ($identity.IsSystem) {
    throw 'Run this command in the same interactive logon session as Explorer.'
}
if (-not ('F2FSwin.Drive' -as [type])) {
    Add-Type -LiteralPath "$PSScriptRoot\F2FSwinDrive.cs"
}

# Only list metadata. The Linux data type alone does not identify a file system.
$partitions = @(Get-Partition | Where-Object { $_.Guid -and [guid]$_.Guid -ne [guid]::Empty })
if ($PSCmdlet.ParameterSetName -eq 'List') {
    foreach ($entry in $partitions) {
        if ([guid]$entry.GptType -eq [F2FSwin.Drive]::LinuxData) {
            [pscustomobject]@{
                Disk = $entry.DiskNumber
                Partition = $entry.PartitionNumber
                Size = $entry.Size
                PartitionId = [guid]$entry.Guid
            }
        }
    }
    return
}

$matchesById = @($partitions | Where-Object { [guid]$_.Guid -eq $PartitionId })
if ($matchesById.Count -ne 1) { throw 'Expected exactly one partition with the specified GPT ID.' }
$p = $matchesById[0]
if ([guid]$p.GptType -ne [F2FSwin.Drive]::LinuxData -or $p.IsBoot -or $p.IsSystem -or $p.IsOffline) {
    throw 'Select an online Linux filesystem data partition.'
}
if ((Get-Service -Name F2FSwin).Status -ne 'Running') { throw 'Start the F2FSwin driver first.' }
if (!$Info -and !$Action) {
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Write-Warning 'Explorer may not see this elevated drive. Use a normal PowerShell window for Explorer.'
    }
    if ([Console]::IsInputRedirected) { throw 'Use an interactive console or supply -Action.' }
}
$drive = [F2FSwin.Drive]::new($p.DiskNumber, $p.PartitionNumber, $PartitionId, $p.Offset, $p.Size)
try {
    if ($Info) {
        [pscustomobject]@{
            Disk = $p.DiskNumber
            Partition = $p.PartitionNumber
            PartitionId = $PartitionId
            Size = $p.Size
            FileSystem = 'F2FS'
            Label = $drive.Label
            ReadOnly = $true
            Dirty = $drive.Dirty
        }
        return
    }
    if ($drive.Dirty) {
        Write-Warning 'Pending F2FS recovery. This view is read-only. Use Linux to recover a separate copy.'
    }
    $Letter = $Letter.ToUpperInvariant()
    $path = $Letter + ':\'
    $drive.Connect([char]$Letter)
    if ($Action) {
        & $Action $path
    } else {
        Write-Host "$path  F2FS (read-only)  $($drive.Label)"
        Write-Host 'Close files and press Enter here to release the drive letter.'
        Start-Process -FilePath "$env:WINDIR\explorer.exe" -ArgumentList $path
        while ($true) {
            if ([Console]::KeyAvailable -and [Console]::ReadKey($true).Key -eq 'Enter') { break }
            Start-Sleep -Milliseconds 800
            try { $drive.CheckConnection() }
            catch { throw "Lost the drive or partition. Releasing $path. $($_.Exception.GetBaseException().Message)" }
        }
    }
}
finally {
    $drive.Dispose()
}
