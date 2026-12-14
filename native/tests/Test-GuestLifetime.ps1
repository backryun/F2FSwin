# SPDX-License-Identifier: GPL-3.0-only
# Read-only ETW collector for the F2FSwin test VM. Start before attaching a test disk.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Start','Stop','Report')][string]$Phase,
    [ValidatePattern('^[a-zA-Z0-9]{1,12}$')][string]$Trial = 'sample'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
    (Get-Service F2FSwin).Status -ne 'Running') { throw 'Unexpected guest or service state.' }
$provider = '{5e875281-c3cc-48eb-9e98-dae83edafa6d}'
$session = 'F2FSwinLife-' + $Trial
$path = Join-Path $env:TEMP ($session + '.etl')
if ($Phase -eq 'Start') {
    if (Test-Path -LiteralPath $path) { throw "An earlier trace exists at $path." }
    & logman.exe start $session -ets -p $provider 0x1 4 -o $path -bs 64 -nb 4 32 -max 16 -f bincirc
    if ($LASTEXITCODE) { throw 'Failed to start ETW.' }
    "Recording $session"
    return
}
if ($Phase -eq 'Stop') {
    & logman.exe stop $session -ets
    if ($LASTEXITCODE) { throw 'Failed to stop ETW.' }
}
$opens = @{}
$seen = @{}
$first = $null
$total = 0
$last = ''
$pattern = 'F2 (\d+) ([a-z]+) (\d+) ([VDF-]) (\d+) (\d+) (\d+) (\d+) (\d+) ([0-9a-fA-F]+) (\d+)'
Get-WinEvent -Path $path -Oldest | ForEach-Object {
    $line = $_.ToXml()
    if ($_.ProviderId -ne [guid]$provider) { return }
    # Get-WinEvent may expose string-only ETW data as hex in ProcessingErrorData.
    if ($line -match '<EventPayload>([0-9a-fA-F]{4,576})</EventPayload>') {
        $hex = $Matches[1]
        if ($hex.Length % 4) { throw 'Invalid UTF-16 payload.' }
        $bytes = [byte[]]::new($hex.Length / 2)
        for ($i = 0; $i -lt $bytes.Length; ++$i) {
            $bytes[$i] = [Convert]::ToByte($hex.Substring(2 * $i, 2), 16)
        }
        $line = [Text.Encoding]::Unicode.GetString($bytes)
    }
    if ($line -match $pattern) {
        $total++
        if (!$first) { $first = $_.TimeCreated }
        $ms = [int]($_.TimeCreated - $first).TotalMilliseconds
        $vol = $Matches[1]
        $action = $Matches[2]
        $id = $vol + '.' + $Matches[3]
        $kind = $Matches[4]
        $counts = 'live=' + $Matches[5] + ' obj=' + $Matches[6] + ' vpb=' + $Matches[7]
        $section = $Matches[8]
        $arg = $Matches[9]
        $access = $Matches[10]
        $state = "V$vol $action $counts"
        if ($action -eq 'open') {
            $opens[$id] = "$kind PID=$arg access=$access"
        } elseif ($action -eq 'cleanup') {
            $opens[$id] = [string]$opens[$id] + " cleaned section=$section"
        } elseif ($action -eq 'close') {
            if ($seen.ContainsKey($id)) { "$ms ms close $id " + $opens[$id] }
            $opens.Remove($id)
        } elseif ($action -in 'lock','detach','release','retire','mount','pnp') {
            if ($action -eq 'pnp') { $state += " minor=$arg" }
            if ($state -ne $last) {
                "$ms ms $state"
                $last = $state
                if ($action -in 'lock','detach') {
                    foreach ($key in $opens.Keys) {
                        if ($key -ne $id -and $key.StartsWith($vol+'.')) {
                            "  outstanding $key " + $opens[$key]
                            $seen[$key] = $true
                        }
                    }
                }
            }
        }
    }
}
if (!$total) { throw 'No decoded F2 events. Check that ETW started before the test.' }
"Decoded $total events. Remaining objects: $($opens.Count)"
foreach ($key in $opens.Keys) { "  remaining $key " + $opens[$key] }
