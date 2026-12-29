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
    }
} } } }
# BitLocker. The user comes back $early times with Secure Boot on, and turns it
# off by way of the window or alone. Others may have suspended it before. Windows
# counts a start before or after setup acts on it.
$starts = 0
foreach ($window in $true, $false) { foreach ($early in 0, 1, 2) { foreach ($before in -1, 0, 1, 2, 9) { foreach ($order in 0..31) {
    $name = "window=$window early=$early before=$before order=$order"
    $on = $before -lt 0; $left = [Math]::Max($before, 0); $sb = $true; $set = $false; $active = $false; $step = ''
    for ($boot = 0; $step -ne 'InstallDriver'; ++$boot) {
        Assert ($boot -lt 9) "$name does not end"
        $late = ($order -shr $boot) -band 1
        $counts = { if ($script:left -gt 0 -and --$script:left -eq 0) { $script:on = $true } }
        if ($boot -and !$late) { . $counts }
        $step = [F2FSwin.Plan]::Next($sb, $active, $set, 0)
        if ($step -eq 'InstallDriver') { break }
        if (!$boot -or $window -or $step -ne 'OpenFirmware') {
            $restarts = [F2FSwin.Plan]::Restarts($step)
            if ([F2FSwin.Plan]::Suspend($on, $left, $restarts)) { $on = $false; $left = $restarts }
        }
        if ($boot -and $late) { . $counts }
        # Something that BitLocker checks changes now, so the next start needs it off.
        if ($step -eq 'SetTestSigning') { $set = $active = $true; Assert (!$on) "$name asks for the recovery key after test signing" }
        elseif ($boot -ge $early) { $sb = $false; Assert (!$on) "$name asks for the recovery key after Secure Boot" }
        ++$starts
    }
} } } }
$x64 = 0x8664; $arm64 = 0xAA64
foreach ($case in @(26100, $x64, $true), @(26300, $x64, $true), @(28000, $x64, $true), @(22631, $x64, $false),
    @(19045, $x64, $false), @(7601, 0, $false), @(26300, $arm64, $false)) {
    Assert ([F2FSwin.Plan]::Supports($case[0], $case[1]) -eq $case[2]) "build $($case[0]) on $($case[1])"
}
"PASS setup steps for every combination of Secure Boot and test signing, and BitLocker over $starts restarts."
