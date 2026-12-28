# SPDX-License-Identifier: GPL-3.0-only
# Read and change randomly damaged volumes with the address sanitizer of MSVC.
[CmdletBinding()]
param(
    [string]$VisualStudioPath,
    [long]$First = 1, # Other seeds damage other places.
    [int]$Count = 500, # Per image.
    [int]$Jobs = 4,
    [string[]]$Image,
    [string]$Save # Only write the damaged volumes to this folder, for Test-GuestDamage.ps1.
)
$ErrorActionPreference = 'Stop'
$native = (Resolve-Path -LiteralPath "$PSScriptRoot\..").Path
. (Join-Path $native 'WindowsKit.ps1')
$output = (New-Item -Force -ItemType Directory -Path "$native\..\.lab\damage_tests").FullName
$program = Join-Path $output 'damage.exe'
Invoke-F2KitBuild -VisualStudioPath $VisualStudioPath -Action {
    param($tools)
    Push-Location -LiteralPath $output
    try {
        Invoke-F2BuildTool $tools.Compiler @(
            '/nologo','/std:c17','/utf-8','/O2','/Zi','/W4','/WX','/fsanitize=address',
            "$PSScriptRoot\damage.c","$native\f2verity.c","$native\f2lz4.c","$native\f2lzo.c","$native\f2zstd.c","$native\f2unicode.c",
            "/Fe:$program",'/link','/INCREMENTAL:NO'
        )
    } finally {
        Pop-Location
    }
    # The library of the sanitizer is next to the compiler, which is in PATH here.
    $more = if ($Save) { '--save', (New-Item -Force -ItemType Directory -Path $Save).FullName }
    & uv run --quiet --directory $PSScriptRoot --no-sync -- python -I test_damage.py $program --first $First --count $Count --jobs $Jobs @more @(@($Image) -split ',' -ne '')
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}
