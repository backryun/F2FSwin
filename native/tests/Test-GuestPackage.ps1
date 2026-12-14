# SPDX-License-Identifier: GPL-3.0-only
# Exercise the primitive driver INF in an elevated, disposable Hyper-V guest.
# The caller stages the signed package and controls reboots and test disks.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Absent','Install','Start','Remove')][string]$Phase,
    [string]$Package
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
    (Get-CimInstance Win32_ComputerSystem).Model -ne 'Virtual Machine') {
    throw 'Wrong Hyper-V guest.'
}
if (![Environment]::Is64BitProcess -or
    !([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run from an elevated x64 Windows PowerShell session.'
}

$serviceKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\F2FSwin'
$store = "$env:SystemRoot\System32\DriverStore\FileRepository"
function Get-F2Package {
    Get-WindowsDriver -Online | Where-Object {
        [IO.Path]::GetFileName($_.OriginalFileName) -eq 'f2fswin.inf'
    }
}
function Assert-F2Absent {
    if (@(Get-F2Package).Count) { throw 'F2FSwin is still in the Driver Store.' }
    if ((Test-Path -LiteralPath $serviceKey) -or (Get-Service -Name F2FSwin -ErrorAction SilentlyContinue)) {
        throw 'The F2FSwin service still exists. Check for pending deletion before reinstalling.'
    }
    if (Test-Path -LiteralPath "$env:SystemRoot\System32\drivers\f2fswin.sys") {
        throw 'A manually installed f2fswin.sys is still present.'
    }
    'PASS no F2FSwin package, service or manual driver'
}
if ($Phase -eq 'Absent') { Assert-F2Absent; return }
if (!$Package) { throw 'Specify the signed package directory.' }
$Package = (Get-Item -LiteralPath $Package).FullName
$inf = Join-Path $Package 'f2fswin.inf'
$sys = Join-Path $Package 'f2fswin.sys'
$cat = Join-Path $Package 'f2fswin.cat'
$hashes = @{}
foreach ($path in $inf,$sys,$cat) {
    $hashes[[IO.Path]::GetFileName($path)] = (Get-FileHash -LiteralPath $path).Hash
}
function Assert-F2Match([string]$Path, [string]$Name) {
    if ((Get-FileHash -LiteralPath $Path).Hash -ne $hashes[$Name]) {
        throw "Unexpected contents of $Path"
    }
}
function Get-F2InstalledInf([switch]$AllowStagedOnly) {
    $entries = @(Get-F2Package)
    if ($entries.Count -ne 1 -or $entries[0].ProviderName -ne 'F2FSwin' -or
        $entries[0].Driver -notmatch '^oem[0-9]+\.inf$') { throw 'Expected one F2FSwin OEM INF.' }
    $entry = $entries[0]
    $dir = [IO.Path]::GetDirectoryName($entry.OriginalFileName)
    if ([IO.Path]::GetDirectoryName($dir) -ne $store -or
        [IO.Path]::GetFileName($dir) -notmatch '^f2fswin\.inf_amd64_[a-f0-9]+$') {
        throw "Unexpected package directory $dir"
    }
    $published = Join-Path "$env:SystemRoot\INF" $entry.Driver
    Assert-F2Match $published 'f2fswin.inf'
    foreach ($name in $hashes.Keys) { Assert-F2Match (Join-Path $dir $name) $name }
    # An interrupted installation may have staged the package before AddService.
    if ($AllowStagedOnly -and !(Test-Path -LiteralPath $serviceKey) -and
        !(Get-Service -Name F2FSwin -ErrorAction SilentlyContinue)) {
        Write-Host "Matched staged $($entry.Driver) without a registered service"
        return $published
    }
    $svc = Get-ItemProperty -LiteralPath $serviceKey
    $image = [Environment]::ExpandEnvironmentVariables($svc.ImagePath)
    $image = $image -replace '^\\SystemRoot\\', "$env:SystemRoot\" -replace '^\\\?\?\\', ''
    if ($svc.Type -ne 2 -or $svc.Start -ne 3 -or $image -ne (Join-Path $dir 'f2fswin.sys')) {
        throw "Unexpected service type, start mode or image path $image"
    }
    Write-Host "PASS $($entry.Driver) demand-start file system, matching INF, SYS and CAT"
    Write-Host $image
    return $published
}

if ($Phase -in 'Install','Remove' -and !('F2PackageApi' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class F2PackageApi {
    [DllImport("newdev.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern bool DiInstallDriver(IntPtr parent, string inf, uint flags, out bool reboot);
    [DllImport("newdev.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern bool DiUninstallDriver(IntPtr parent, string inf, uint flags, out bool reboot);
}
'@
}
$reboot = $false
if ($Phase -eq 'Install') {
    Assert-F2Absent
    if ((Get-AuthenticodeSignature -LiteralPath $cat).Status -ne 'Valid') {
        throw 'Expected a trusted, signed catalog.'
    }
    $ok = [F2PackageApi]::DiInstallDriver([IntPtr]::Zero, $inf, 0, [ref]$reboot)
    if (!$ok) { throw [ComponentModel.Win32Exception]::new([Runtime.InteropServices.Marshal]::GetLastWin32Error()) }
    "DiInstallDriver succeeded. Reboot required = $reboot"
    if (!$reboot) { $null = Get-F2InstalledInf }
    return
}
$published = Get-F2InstalledInf -AllowStagedOnly:($Phase -eq 'Remove')
$service = Get-Service -Name F2FSwin -ErrorAction SilentlyContinue
if (!$service -and ($Phase -ne 'Remove' -or (Test-Path -LiteralPath $serviceKey))) {
    throw 'Missing service registration.'
}
if ($service) {
    try {
        if ($service.Status -ne 'Stopped') {
            throw 'Reboot the guest and run this phase before starting the driver.'
        }
    } finally { $service.Dispose() }
}
if ($Phase -eq 'Start') {
    & "$env:SystemRoot\System32\sc.exe" start F2FSwin
    if ($LASTEXITCODE -or (Get-Service -Name F2FSwin).Status -ne 'Running') {
        throw 'F2FSwin did not start.'
    }
    'PASS F2FSwin stopped -> running'
    return
}
$ok = [F2PackageApi]::DiUninstallDriver([IntPtr]::Zero, $published, 0, [ref]$reboot)
if (!$ok) { throw [ComponentModel.Win32Exception]::new([Runtime.InteropServices.Marshal]::GetLastWin32Error()) }
"DiUninstallDriver succeeded. API reboot flag = $reboot"
# The package can disappear while SCM still has a pending deletion.
$pending = Get-ItemPropertyValue -LiteralPath $serviceKey -Name DeleteFlag -ErrorAction SilentlyContinue
if ($reboot -or $pending -eq 1) {
    Write-Warning 'Removal pending. Reboot the guest and run the Absent phase before reinstalling.'
    return
}
Assert-F2Absent
