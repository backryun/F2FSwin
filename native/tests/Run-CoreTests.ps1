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
        "$native\f2write.c","$native\f2verity.c","$native\f2lz4.c","$native\f2lzo.c","$native\f2zstd.c","$native\f2unicode.c",$bridge,"/Fe:$dll",
        'bcrypt.lib',
        '/link','/EXPORT:f2_volume_dirty','/EXPORT:f2_lookup_exact','/EXPORT:f2_fold_name','/EXPORT:f2_fold_utf8','/EXPORT:f2_inode','/EXPORT:f2_inode_batch','/EXPORT:f2_xattrs','/EXPORT:f2_read','/EXPORT:f2_read_cancellable','/EXPORT:f2_readlink',
        '/EXPORT:f2_list_inode','/EXPORT:f2_read_listed','/EXPORT:f2_ranges','/EXPORT:f2_extents','/EXPORT:f2_storage_size','/EXPORT:f2_open_verity','/EXPORT:f2_read_verified','/EXPORT:f2_next','/EXPORT:f2_lz4_decode','/EXPORT:f2_lzo_decode','/EXPORT:f2_zstd_workspace_size','/EXPORT:f2_zstd_decode',
        '/EXPORT:f2_writer_close','/EXPORT:f2_write','/EXPORT:f2_replace','/EXPORT:f2_needs_commit','/EXPORT:f2_resize','/EXPORT:f2_set_status','/EXPORT:f2_is_changed','/EXPORT:f2_free_blocks','/EXPORT:f2_missing_blocks','/EXPORT:f2_promise','/EXPORT:f2_used_blocks','/EXPORT:f2_create','/EXPORT:f2_link','/EXPORT:f2_make_symlink','/EXPORT:f2_remove','/EXPORT:f2_rename','/EXPORT:f2_commit','/EXPORT:f2_clean','/EXPORT:f2_is_worn','/EXPORT:f2_is_spent','/EXPORT:f2_take_stale','/EXPORT:f2_mark_stale','/EXPORT:f2_set_label','/EXPORT:f2_set_xattrs'
    )
    Push-Location -LiteralPath $output
    try {
        Invoke-F2BuildTool $tools.Compiler $opts
    } finally {
        Pop-Location
    }
}
$tests = @(
    'test_core.py'
    'test_random.py'
    'test_linux738.py'
    'test_sparse.py'
    'test_extents.py'
    'test_nat.py'
    'test_sectors.py'
    'test_recovery.py'
    'test_orphans.py'
    'test_replay.py'
    'test_reuse.py'
    'test_fsync.py'
    'test_claims.py'
    'test_dirs.py'
    'test_fold_replay.py'
    'test_ea_replay.py'
    'test_noic_replay.py'
    'test_readonly.py'
    'test_readonly16.py'
    'test_packed.py'
    'test_wide.py'
    'test_combined.py'
    'test_links.py'
    'test_lookup.py'
    'test_names.py'
    'test_inode_batch.py'
    'test_casefold.py'
    'test_xattr.py'
    'test_verity.py'
    'test_lz4.py'
    'test_lzo.py'
    'test_compression.py'
    'test_zstd.py'
    'test_clusters.py'
    'test_codec_reads.py'
    'test_write.py'
)
foreach ($test in $tests) {
    & uv run --quiet --directory $PSScriptRoot --no-sync -- python -I $test $dll
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
