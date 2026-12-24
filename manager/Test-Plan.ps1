# SPDX-License-Identifier: GPL-3.0-only
# Walk through every combination of boot settings without touching any.
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
Add-Type -Path "$PSScriptRoot\Plan.cs"
function Assert([bool]$Condition, [string]$Text) { if (!$Condition) { throw "FAIL $Text" } }

# The user turns Secure Boot off at the first or a later restart, or never.
# Windows honors test signing, or a policy keeps it off.
foreach ($secureBoot in $true, $false) { foreach ($preset in $true, $false) { foreach ($honored in $true, $false) { foreach ($offAt in 1, 3, 99) {
    if ($secureBoot -and $preset) { continue } # Windows cannot start like this.
    $name = "secureBoot=$secureBoot testSigning=$preset honored=$honored offAt=$offAt"
    $sb = $secureBoot; $active = $preset; $set = $false; $steps = @()
    for ($boots = 0; $boots -lt 20; ++$boots) {
        $step = [F2FSwin.Plan]::Next($sb, $active, $set, $boots)
        $steps += $step
        if ($step -in 'InstallDriver', 'GiveUp') { break }
        Assert ([F2FSwin.Plan]::Restarts($step) -ge 1) "$name restarts without suspending BitLocker"
        if ($step -eq 'SetTestSigning') { Assert (!$sb) "$name sets test signing under Secure Boot"; $set = $true }
        if ($boots + 1 -ge $offAt) { $sb = $false }
        if ($set) { $active = $honored }
    }
    $works = $preset -or ($honored -and (!$secureBoot -or $offAt -lt 99))
    Assert ($steps[-1] -eq $(if ($works) { 'InstallDriver' } else { 'GiveUp' })) "$name ends with $($steps -join ', ')"
    Assert (@($steps | Where-Object { $_ -eq 'SetTestSigning' }).Count -le 1) "$name repeats a restart"
    if ($works -and $secureBoot -and $offAt -eq 1) {
        Assert ("$steps" -eq 'OpenFirmware SetTestSigning InstallDriver') "$name takes $steps"
        Assert ([F2FSwin.Plan]::Restarts('OpenFirmware') -eq 2) 'BitLocker must sit out both restarts'
    }
} } } }
$x64 = 0x8664; $arm64 = 0xAA64
foreach ($case in @(26100, $x64, $true), @(26300, $x64, $true), @(28000, $x64, $true), @(22631, $x64, $false),
    @(19045, $x64, $false), @(7601, 0, $false), @(26300, $arm64, $false)) {
    Assert ([F2FSwin.Plan]::Supports($case[0], $case[1]) -eq $case[2]) "build $($case[0]) on $($case[1])"
}
'PASS setup steps for every combination of Secure Boot and test signing.'
