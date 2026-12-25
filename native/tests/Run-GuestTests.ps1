# SPDX-License-Identifier: GPL-3.0-only
# Run the tests of every attached single-disk fixture in the test VM. The driver
# must be running. Benchmarks and tests that need several disks, a host action
# or a writable fixture are not included.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string[]]$Test = '*', # Names or wildcards from $plan.
    [ValidateRange(1,3600)][int]$TimeoutSeconds = 300
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
    (Get-CimInstance Win32_ComputerSystem).Model -ne 'Virtual Machine') { throw 'Wrong guest. No action taken.' }
if (!([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'The guest session is not elevated.' }
$lab = Join-Path $env:ProgramFiles 'F2FSwinLab'
if ((Get-Item -LiteralPath $lab).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected lab directory.' }
# In the test VM LastBootUpTime was 2 s later than this event and could miss the first ones.
$boot = (Get-WinEvent -MaxEvents 1 -FilterHashtable @{
    LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-General'; Id = 12 }).TimeCreated

# Test-GuestMount.ps1 option of each fixture, then its Test-Guest*.ps1 scripts.
$plan = [ordered]@{
    ''                     = 'Read', 'Times', 'Sparse', 'Dirty', 'Space', 'Extents', 'Locks -Modern'
    '-Sample'              = 'Idle', 'Dismount', 'Dismount -MappedView', 'Sample', 'Cancel', 'Cancel -Cached',
                             'Extents -Sample', 'Locks -Sample', 'FastRead', 'Programs', 'Open', 'Parallel', 'Pause'
    '-Links'               = 'Links', 'Locks', 'Stat'
    '-Lookup'              = 'Lookup', 'Lookup -Filtered', 'Lookup -ListedId'
    '-Casefold'            = 'Casefold', 'Stat -Casefold'
    '-Names'               = 'Names'
    '-InodeErrors'         = 'InodeErrors'
    '-Walk'                = 'Walk'
    '-Small'               = 'SmallFiles'
    '-Fragmented'          = 'Extents -Fragmented'
    '-ExternalHole'        = 'Sparse -ExternalHole'
    '-Xattr'               = 'Xattr'
    '-Verity'              = 'Verity', 'Extents -Verity', 'FastRead -Verity', 'SmallFiles -Verity'
    '-VerityCorrupt'       = 'Verity -Corrupt'
    '-ReadonlyLayout'      = 'Readonly', 'Space -ReadonlyLayout'
    '-Readonly16 Plain'    = 'Readonly -Readonly16 Plain'
    '-Readonly16 Packed'   = 'Readonly -Readonly16 Packed'
    '-Readonly16 Conflict' = 'Readonly -Readonly16 Conflict'
    '-PackedSsa'           = 'Packed', 'Space -PackedSsa', 'Stat -PackedSsa'
    '-PackedScattered'     = 'Packed -Scattered', 'Extents -PackedScattered'
    '-PlainSsa'            = 'Packed -Plain'
    '-Wide'                = 'Wide', 'Space -Wide', 'Storage -Wide', 'FastRead -Wide', 'SmallFiles -Wide'
    '-Combined'            = 'Wide -Combined', 'Storage -Combined', 'Locks -Combined', 'FastRead -Combined',
                             'SmallFiles -Combined'
    '-Recovery'            = 'Recovery', 'Dirty -Recovery', 'Space -Recovery'
    '-Remount'             = 'Recovery -Remount', 'Dirty -Remount', 'Space -Remount'
    '-Replay'              = 'Replay', 'Sparse -Replay'
    '-ReplayConflict'      = 'Replay -Conflict'
    '-LargeNat'            = 'Nat'
    '-Lz4'                 = 'Lz4', 'Storage', 'FastRead -Lz4', 'SmallFiles -Lz4'
    '-Lz4BadHeaders'       = 'Lz4Errors'
    '-BadLz4Tokens'        = 'Lz4Tokens'
    '-Lzo'                 = 'Lzo', 'FastRead -Lzo', 'SmallFiles -Lzo'
    '-Clusters'            = 'Lz4 -Clusters', 'Storage -Clusters', 'Extents -Clusters', 'FastRead -Clusters',
                             'SmallFiles -Clusters'
    '-BadClusters'         = 'ClusterErrors'
    '-Zstd160'             = 'Lz4 -Zstd160'
    '-ZeroSlots'           = 'Lz4 -ZeroSlots'
}
$manifests = @{
    'Read'           = 'linux-7.3.8-expected.json'
    'Sample'         = 'expected.sha256'
    'Lz4'            = 'lz4-7.3.8-expected.json'
    'Lz4 -Clusters'  = 'cluster-7.3.8-expected.json'
    'Lz4 -Zstd160'   = 'cluster-7.3.8-expected.json'
    'Lz4 -ZeroSlots' = 'zero-slots-expected.json'
    'Lz4Tokens'      = 'cluster-7.3.8-expected.json'
    'ClusterErrors'  = 'cluster-7.3.8-expected.json'
}

$Test = $Test -split ','
$mount = "$PSScriptRoot\Test-GuestMount.ps1"
$disks = @(Get-Disk | Where-Object { !$_.IsBoot -and !$_.IsSystem })
$used = [IO.Directory]::GetLogicalDrives().Substring(0,1) + (Get-PSDrive).Name
$free = [Collections.Queue]@([char[]](68..90) | Where-Object { [string]$_ -notin $used })
$tested = @()
$runs = @(foreach ($fixture in $plan.Keys) {
    $names = @($plan[$fixture] | Where-Object { $name = $_; @($Test | Where-Object { $name -like $_ }).Count })
    if (!$names.Count) { continue }
    $option = @{}
    if ($fixture) {
        $key, $value = $fixture.Substring(1) -split ' '
        $option[$key] = if ($value) { $value } else { $true }
    }
    $id = & $mount -VMId $VMId -Identify @option
    $disk = @($disks | Where-Object { $_.Guid -and [guid]$_.Guid -eq $id.Disk })
    if (!$disk.Count) { continue }
    $tested += $disk.Number
    # A disk with the wrong partition still runs, so that its tests report it.
    $part = @(Get-Partition -DiskNumber $disk[0].Number -ErrorAction SilentlyContinue |
        Where-Object { $_.Guid -and [guid]$_.Guid -eq $id.Partition -and [int]$_.DriveLetter })
    $letter = if ($part.Count) { $part[0].DriveLetter } elseif ($free.Count) { $free.Dequeue() }
              else { throw 'Not enough free drive letters. Attach fewer disks.' }
    foreach ($name in $names) {
        [pscustomobject]@{ Test = $name; Letter = $letter; Result = ''; Seconds = 0.0; Reason = '' }
    }
})
foreach ($pattern in $Test) {
    if (!@($runs | Where-Object { $_.Test -like $pattern }).Count) {
        throw "No attached fixture has a test named '$pattern'."
    }
}

if (!('F2FSwinTests.Job' -as [type])) {
    Add-Type -Namespace F2FSwinTests -Name Job -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError = true)]
public static extern IntPtr CreateJobObjectW(IntPtr security, IntPtr name);
[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool TerminateJobObject(IntPtr job, uint code);
[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool CloseHandle(IntPtr handle);
'@
}
# The job holds the test process and its children, so nothing else is stopped.
function Invoke-GuestTest($Run, [string]$Output, [string]$Errors) {
    $name, $extra = $Run.Test -split ' ', 2
    $common = "-VMId $VMId -Letter $($Run.Letter)"
    $script = "& '$PSScriptRoot\Test-Guest$name.ps1'"
    $command = if ($name -eq 'Read') { "`$m = & '$mount' $common; $script -Root `$m.Root" }
               else { "$script $common $extra" }
    if ($manifests[$Run.Test]) {
        $file = Join-Path $PSScriptRoot $manifests[$Run.Test]
        if (!(Test-Path -LiteralPath $file)) { $file = "$PSScriptRoot\..\..\tests\fixtures\$($manifests[$Run.Test])" }
        $command += " -Manifest '$file'"
    }
    $command = "[Console]::OutputEncoding = [Text.UTF8Encoding]::new(); try { $command; exit 0 } catch { " +
        "[Console]::Error.WriteLine(`$_.Exception.GetBaseException().Message); " +
        "[Console]::Error.WriteLine(`$_.ScriptStackTrace); exit 1 }"
    $job = [F2FSwinTests.Job]::CreateJobObjectW([IntPtr]::Zero, [IntPtr]::Zero)
    if ($job -eq [IntPtr]::Zero) { throw 'CreateJobObjectW failed.' }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    try {
        $process = Start-Process "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -PassThru `
            -ArgumentList "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command `"$command`"" `
            -WindowStyle Hidden -RedirectStandardOutput $Output -RedirectStandardError $Errors
        if (![F2FSwinTests.Job]::AssignProcessToJobObject($job, $process.Handle)) {
            $process.Kill()
            throw 'AssignProcessToJobObject failed.'
        }
        if ($process.WaitForExit($TimeoutSeconds * 1000)) {
            $Run.Result = if ($process.ExitCode) { 'FAIL' } else { 'PASS' }
            if ($process.ExitCode) { $Run.Reason = "exit code $($process.ExitCode)" }
        } else {
            $Run.Result = 'TIMEOUT'
            $Run.Reason = "stopped after $TimeoutSeconds s"
            $null = [F2FSwinTests.Job]::TerminateJobObject($job, 1)
            if (!$process.WaitForExit(10000)) { $Run.Reason = "PID $($process.Id) does not exit" }
        }
    } finally {
        $Run.Seconds = $timer.Elapsed.TotalSeconds
        $null = [F2FSwinTests.Job]::TerminateJobObject($job, 1)
        $null = [F2FSwinTests.Job]::CloseHandle($job)
    }
}

$folder = (New-Item -ItemType Directory -Path "$lab\run-$(Get-Date -Format yyyyMMdd-HHmmss)").FullName
# Write through, so that the log names the running test after a bug check.
$log = [IO.StreamWriter]::new([IO.FileStream]::new("$folder\run.log", [IO.FileMode]::CreateNew,
    [IO.FileAccess]::Write, [IO.FileShare]::Read, 4096, [IO.FileOptions]::WriteThrough), [Text.UTF8Encoding]::new($true))
$log.AutoFlush = $true
try {
    for ($i = 0; $i -lt $runs.Count; $i++) {
        $run = $runs[$i]
        Write-Progress -Activity 'F2FSwin guest tests' -Status "$($i + 1)/$($runs.Count) $($run.Test)" `
            -PercentComplete (100 * $i / $runs.Count)
        $log.WriteLine("==== $($run.Test), drive $($run.Letter), $(Get-Date -Format HH:mm:ss)")
        $files = "$folder\$i.out", "$folder\$i.err"
        Invoke-GuestTest $run $files[0] $files[1]
        $errors = @(Get-Content -LiteralPath $files[1] -Encoding UTF8)
        foreach ($line in @(Get-Content -LiteralPath $files[0] -Encoding UTF8) + $errors) { $log.WriteLine($line) }
        if ($run.Result -eq 'FAIL' -and $errors.Count) { $run.Reason = $errors[0] }
        $log.WriteLine("==== $($run.Result) $($run.Reason)")
        Remove-Item -LiteralPath $files -ErrorAction SilentlyContinue
    }
    Write-Progress -Activity 'F2FSwin guest tests' -Completed

    # Other providers use the same IDs at the information level.
    $events = @(try {
        Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $boot; Level = 1,2,3
            Id = 41,1001,6008,7,11,15,51,129,153 }
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { throw }
    })
    $dumps = @('MEMORY.DMP', 'Minidump\*.dmp', 'LiveKernelReports\*.dmp', 'LiveKernelReports\*\*.dmp' |
        ForEach-Object { Get-Item "$env:SystemRoot\$_" -ErrorAction SilentlyContinue } |
        Where-Object { $_.LastWriteTime -ge $boot })
    $bad = @($runs | Where-Object { $_.Result -ne 'PASS' })
    $skipped = @($disks | Where-Object { $_.Number -notin $tested })

    $cells = @('{0,-30} {1,-7} {2,7}' -f 'Test','Result','Seconds') * 2
    $cells += $runs | ForEach-Object { '{0,-30} {1,-7} {2,7:F1}' -f $_.Test, $_.Result, $_.Seconds }
    $report = @(
        for ($i = 0; $i -lt $cells.Count; $i += 2) { $cells[$i..($i + 1)] -join '    ' }
        ''
        foreach ($run in $bad) {
            $line = "$($run.Result) $($run.Test): $($run.Reason)"
            $line.Substring(0, [Math]::Min(110, $line.Length))
        }
        if ($skipped.Count) { "Not tested: disk $($skipped.Number -join ', ')" }
        "Since boot at $($boot.ToString('yyyy-MM-dd HH:mm:ss')): $($events.Count) system events, $($dumps.Count) crash dumps"
        $events | Group-Object Id, ProviderName | ForEach-Object { "  $($_.Count) x $($_.Name)" }
        $dumps | ForEach-Object { "  $($_.FullName)" }
        "$($runs.Count - $bad.Count) of $($runs.Count) tests passed. Log: $folder\run.log"
    )
    foreach ($line in $report) { $log.WriteLine($line) }
    $report
} finally {
    $log.Dispose()
}
exit [int]($bad.Count + $events.Count + $dumps.Count -gt 0)
