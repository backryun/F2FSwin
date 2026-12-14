# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([string]$VisualStudioPath)
$ErrorActionPreference = 'Stop'
$native = (Resolve-Path -LiteralPath "$PSScriptRoot\..").Path
. (Join-Path $native 'WindowsKit.ps1')
$output = (New-Item -Force -ItemType Directory -Path "$native\..\.lab\native_tests").FullName
$dll = Join-Path $output 'f2core-tests.dll'
$bridge = Join-Path $PSScriptRoot 'bridge.c'
Invoke-F2KitBuild -VisualStudioPath $VisualStudioPath -Action {
    param($tools)
    $opts = @(
        '/nologo','/std:c17','/utf-8','/O2','/W4','/WX','/LD',
        "$native\f2core.c","$native\f2verity.c","$native\f2lz4.c","$native\f2lzo.c","$native\f2zstd.c","$native\f2unicode.c",$bridge,"/Fe:$dll",
        'bcrypt.lib',
        '/link','/EXPORT:f2_fold_name','/EXPORT:f2_inode','/EXPORT:f2_xattrs','/EXPORT:f2_read','/EXPORT:f2_read_cancellable','/EXPORT:f2_readlink',
        '/EXPORT:f2_open_verity','/EXPORT:f2_read_verified','/EXPORT:f2_next','/EXPORT:f2_lz4_decode','/EXPORT:f2_lzo_decode','/EXPORT:f2_zstd_workspace_size','/EXPORT:f2_zstd_decode'
    )
    Push-Location -LiteralPath $output
    try {
        Invoke-F2BuildTool $tools.Compiler $opts
    } finally {
        Pop-Location
    }
}
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_core.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_linux738.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_readonly.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_links.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_casefold.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_xattr.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_verity.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_lz4.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_lzo.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_compression.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_zstd.py" $dll
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& uv run --quiet --no-project -- python -I "$PSScriptRoot\test_clusters.py" $dll
exit $LASTEXITCODE
