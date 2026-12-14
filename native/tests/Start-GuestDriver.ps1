# SPDX-License-Identifier: GPL-3.0-only
# Guest-only smoke test. Use a disposable VM with a known checkpoint, never the host.
# A test-signed binary is loaded as an on-demand, non-PnP filesystem service.
# No trust roots or automatic start entries are added.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Inspect','Sign','Load')] [string]$Phase,
    [string]$ExpectedDriverHash,
    [string]$ExpectedSignToolHash
)
Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'
$vmInfo = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$vmInfo.VirtualMachineId -ne $VMId) {
    throw 'Wrong guest. No action taken.'
}
if ((Get-CimInstance Win32_ComputerSystem).Model -ne 'Virtual Machine') { throw 'Expected a Hyper-V guest.' }
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (!$admin) { throw 'The guest session is not elevated.' }
$lab = Join-Path $env:ProgramFiles 'F2FSwinLab'
$source = Join-Path $lab 'f2fswin.sys'
$tool = Join-Path $lab 'signtool.exe'
$testImage = Join-Path $lab 'TestSigned.sys'
$installed = Join-Path $env:SystemRoot 'System32\drivers\f2fswin.sys'
$sc = Join-Path $env:SystemRoot 'System32\sc.exe'
function Confirm-FileDigest([string]$File,[string]$Digest) {
    if ($Digest -notmatch '^[0-9a-f]{64}$' -or (Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash -ne $Digest) {
        throw ('File digest mismatch: ' + $File)
    }
}
if ($Phase -eq 'Inspect') {
    $drive = Get-BitLockerVolume -MountPoint $env:SystemDrive
    [pscustomobject]@{
        VMId = $VMId
        WindowsBuild = [Environment]::OSVersion.Version.ToString()
        SecureBoot = Confirm-SecureBootUEFI
        BitLocker = [string]$drive.ProtectionStatus
        VolumeState = [string]$drive.VolumeStatus
        ExistingService = Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\F2FSwin'
        ExistingDriver = Test-Path -LiteralPath $installed
        Lab = $lab
    }
    return
}
if ((Get-Item -LiteralPath $lab).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected staging path.' }
if ((Test-Path -LiteralPath $installed) -or (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\F2FSwin')) {
    throw 'An existing driver or service was found. No replacement attempted.'
}
if ($Phase -eq 'Sign') {
    Confirm-FileDigest $source $ExpectedDriverHash
    Confirm-FileDigest $tool $ExpectedSignToolHash
    $auth = Get-AuthenticodeSignature -LiteralPath $tool
    if ($auth.Status -ne 'Valid' -or $auth.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') {
        throw 'Unverified Windows SDK SignTool.'
    }
    if (Test-Path -LiteralPath $testImage) { throw 'Signed image already exists.' }
    [IO.File]::Copy($source,$testImage,$false)
    $key = New-SelfSignedCertificate -Subject 'CN=F2FSwin VM Local Development' -Type CodeSigningCert -KeyLength 2048 -HashAlgorithm SHA256 -KeyExportPolicy NonExportable -CertStoreLocation 'Cert:\LocalMachine\My' -NotAfter (Get-Date).AddDays(7)
    try {
        $log = & $tool sign /fd SHA256 /sm /s My /sha1 $key.Thumbprint $testImage 2>&1
        if ($LASTEXITCODE) { throw ('Test signing failed: ' + ($log -join ' ')) }
        $embedded = [Security.Cryptography.X509Certificates.X509Certificate]::CreateFromSignedFile($testImage)
        if ($embedded.GetCertHashString() -ne $key.Thumbprint) { throw 'Embedded signature mismatch.' }
        [pscustomobject]@{
            TestSignedHash = (Get-FileHash -LiteralPath $testImage).Hash
            CertificateThumbprint = $key.Thumbprint
        }
    } finally {
        # This key is only used once in the VM.
        Remove-Item -LiteralPath ('Cert:\LocalMachine\My\' + $key.Thumbprint) -DeleteKey -ErrorAction Stop
    }
    return
}
if (Confirm-SecureBootUEFI) { throw 'This lab image needs an approved test VM configuration.' }
Confirm-FileDigest $testImage $ExpectedDriverHash
$null = [Security.Cryptography.X509Certificates.X509Certificate]::CreateFromSignedFile($testImage)
[IO.File]::Copy($testImage,$installed,$false)
Confirm-FileDigest $installed $ExpectedDriverHash
$result = & $sc create F2FSwin type= filesys start= demand error= normal binPath= '\SystemRoot\System32\drivers\f2fswin.sys' 2>&1
if ($LASTEXITCODE) { throw ('Service registration failed: ' + ($result -join ' ')) }
$result = & $sc start F2FSwin 2>&1
if ($LASTEXITCODE) { throw ('Service start failed: ' + ($result -join ' ')) }
$status = (Get-Service -Name F2FSwin).Status
if ($status -ne 'Running') { throw ('Unexpected driver state ' + $status) }
[pscustomobject]@{ Driver = 'F2FSwin'; Status = [string]$status; FileHash = $ExpectedDriverHash }
