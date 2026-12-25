# SPDX-License-Identifier: GPL-3.0-only
# Read UUID and label from the test images, the way the program does it.
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
Add-Type -Path "$PSScriptRoot\Superblock.cs"
function Assert([bool]$Condition, [string]$Text) { if (!$Condition) { throw "FAIL $Text" } }
function Read-Start([string]$Name) {
    $file = [IO.File]::OpenRead("$PSScriptRoot\..\tests\fixtures\$Name.img.gz")
    $zip = [IO.Compression.GZipStream]::new($file, [IO.Compression.CompressionMode]::Decompress)
    $data = [byte[]]::new([F2FSwin.Superblock]::Bytes)
    for ($at = 0; $at -lt $data.Length; $at += $count) {
        $count = $zip.Read($data, $at, $data.Length - $at)
        if (!$count) { throw "$Name is too short" }
    }
    $zip.Dispose()
    , $data
}
# The UUIDs as blkid shows them.
foreach ($case in @('linux-7.3.8', 'fcf2902d-76a6-4053-a386-cd30cadff66e', 'F2FS-MODERN'),
    @('casefold-7.3.8', '870a3fdf-4063-4ff8-aa55-e99f131e6c85', 'F2FS-CASEFOLD')) {
    $data = Read-Start $case[0]
    foreach ($copy in 1024, 5120) { # The second copy counts if the first one is damaged.
        $at = [F2FSwin.Superblock]::Find($data)
        Assert ($at -eq $copy) "$($case[0]) copy at $at"
        Assert ([F2FSwin.Superblock]::Uuid($data, $at) -ceq $case[1]) "UUID of $($case[0])"
        Assert ([F2FSwin.Superblock]::Label($data, $at) -ceq $case[2]) "label $([F2FSwin.Superblock]::Label($data, $at))"
        $data[$copy] = 0
    }
    Assert ([F2FSwin.Superblock]::Find($data) -eq -1) 'no F2FS'
}
$data = [byte[]]::new([F2FSwin.Superblock]::Bytes)
$text = [Text.Encoding]::Unicode.GetBytes("line`nbreak " + ('x' * 40))
[Array]::Copy($text, 0, $data, 1024 + 124, $text.Length)
Assert ([F2FSwin.Superblock]::Label($data, 1024) -ceq ('line?break ' + 'x' * 21)) 'long label with a control character'
'PASS UUID and label from both copies of the superblock.'
