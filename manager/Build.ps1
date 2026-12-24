# SPDX-License-Identifier: GPL-3.0-only
# Build F2FSwin.exe with the test-signed driver inside. Releases use one fixed
# certificate, so that users can compare its thumbprint. Pass your own for a
# private build. Neither key nor certificate belongs in this repository.
[CmdletBinding()]
param(
    [ValidatePattern('^[0-9A-Fa-f]{40}$')][string]$Thumbprint = '02BA1ADFE8B4D08D183598CDAB833516E7A9B8B2',
    [string]$Driver # An unsigned f2fswin.sys that was already built and tested.
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$project = Split-Path $PSScriptRoot
$key = Get-Item -LiteralPath "Cert:\CurrentUser\My\$Thumbprint" -ErrorAction SilentlyContinue
if (!$key -or !$key.HasPrivateKey) { throw "No private key for certificate $Thumbprint in Cert:\CurrentUser\My." }
if (!$Driver) {
    & "$project\native\Build.ps1" -Analyze
    $Driver = "$project\artifacts\native\f2fswin.sys"
}
$signtool = "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.0.28000.0\x64\signtool.exe"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$csc = Join-Path (& $vswhere -latest -products '*' -property installationPath) 'MSBuild\Current\Bin\Roslyn\csc.exe'
foreach ($tool in $signtool, $csc) { if (!(Test-Path -LiteralPath $tool)) { throw "Missing $tool" } }
$inf = Select-String -LiteralPath "$project\native\f2fswin.inf" -Pattern '^DriverVer\s*=\s*\S+?,(\d+\.\d+\.\d+\.\d+)'
$version = $inf.Matches[0].Groups[1].Value

$work = (New-Item -ItemType Directory -Force "$project\artifacts\manager\obj").FullName
$out = "$project\artifacts\manager\F2FSwin.exe"
function Add-Signature([string]$File) {
    & $signtool sign /q /fd sha256 /sha1 $Thumbprint /s My /d F2FSwin $File
    if ($LASTEXITCODE) { throw "signtool failed for $File" }
    $signer = (Get-AuthenticodeSignature -LiteralPath $File).SignerCertificate
    if (!$signer -or $signer.Thumbprint -ne $Thumbprint) { throw "Unexpected signer of $File" }
}
$unsigned = (Get-FileHash -LiteralPath $Driver).Hash
Copy-Item -LiteralPath $Driver -Destination "$work\f2fswin.sys" -Force
Add-Signature "$work\f2fswin.sys"

@"
[assembly: System.Reflection.AssemblyTitle("F2FSwin")]
[assembly: System.Reflection.AssemblyProduct("F2FSwin")]
[assembly: System.Reflection.AssemblyCopyright("GPL-3.0-only")]
[assembly: System.Reflection.AssemblyVersion("$version")]
[assembly: System.Reflection.AssemblyFileVersion("$version")]
"@ | Set-Content -LiteralPath "$work\Version.cs"
$resources = @("/resource:$work\f2fswin.sys,f2fswin.sys")
$resources += Get-ChildItem -LiteralPath "$project\artifacts\native\licenses" -File |
    ForEach-Object { "/resource:$($_.FullName),licenses/$($_.Name)" }
& $csc /nologo /target:winexe /platform:x64 /optimize /deterministic /warnaserror /langversion:7.3 `
    "/win32manifest:$PSScriptRoot\app.manifest" "/out:$out" $resources `
    /r:System.dll /r:System.Core.dll /r:System.Drawing.dll /r:System.Management.dll /r:System.Windows.Forms.dll /r:Microsoft.CSharp.dll `
    (Get-ChildItem -LiteralPath $PSScriptRoot -Filter *.cs).FullName "$work\Version.cs"
if ($LASTEXITCODE) { throw 'csc failed' }
Add-Signature $out
"Driver before signing  $unsigned"
"Driver                 $((Get-FileHash -LiteralPath "$work\f2fswin.sys").Hash)"
"F2FSwin.exe $version    $((Get-FileHash -LiteralPath $out).Hash)"
