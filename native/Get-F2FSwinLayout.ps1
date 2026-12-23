# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
Counts data runs and holes in a regular file on a read-only F2FSwin volume.
.DESCRIPTION
Use -CountOnly for the total number of runs, including holes, in one query.
Use -Extents to stream byte ranges in file order. VolumeOffset is relative to
the F2FS volume and is null for a hole. The last range stops at the file size.
Inline and empty files have no extents. Compressed and fs-verity files are unsupported.
.EXAMPLE
.\Get-F2FSwinLayout.ps1 -LiteralPath 'T:\folder\large.bin'
.EXAMPLE
Get-Item -LiteralPath 'R:\sparse.bin' | .\Get-F2FSwinLayout.ps1 -Extents
#>
[CmdletBinding(DefaultParameterSetName='Summary')]
param(
    [Parameter(Mandatory, Position=0, ValueFromPipeline, ValueFromPipelineByPropertyName)]
    [Alias('FullName')][string[]]$LiteralPath,
    [Parameter(ParameterSetName='Extents')][switch]$Extents,
    [Parameter(ParameterSetName='Count')][switch]$CountOnly
)
begin {
    Set-StrictMode -Version 2
    if (-not ('F2FSwin.Drive' -as [type])) {
        Add-Type -LiteralPath "$PSScriptRoot\F2FSwinDrive.cs" -ErrorAction Stop
    }
}
process {
    foreach ($item in $LiteralPath) {
        $path = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($item)
        if ($path -notmatch '^[A-Za-z]:\\') { throw 'Specify a local drive path.' }
        if ($CountOnly) {
            [pscustomobject]@{ Path = $path; ExtentCount = [F2FSwin.Drive]::CountExtents($path) }
            continue
        }
        $rows = [F2FSwin.Drive]::GetLayout($path, $Extents.IsPresent)
        try {
            while ($rows.MoveNext()) { $rows.Current }
        } finally {
            $rows.Dispose()
        }
    }
}
