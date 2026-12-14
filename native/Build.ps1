[CmdletBinding()]
param([switch]$Analyze, [switch]$CompileOnly)
$ErrorActionPreference = 'Stop'
$project = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
. (Join-Path $PSScriptRoot 'WindowsKit.ps1')
$native = $PSScriptRoot
$obj = (New-Item -ItemType Directory -Force -Path "$project\.lab\native_obj").FullName
$package = (New-Item -ItemType Directory -Force -Path "$project\artifacts\native").FullName
$symbols = (New-Item -ItemType Directory -Force -Path "$project\artifacts\symbols").FullName
Invoke-F2KitBuild -DriverKit -Action {
    param($tools)
    $inc = $tools.Include
    $lib = $tools.Library
    $opts = @('/nologo','/c','/std:c17','/utf-8','/kernel','/Zl','/O2','/Oi','/GS','/guard:cf',
        '/Zi','/W4','/WX','/D_AMD64_','/DAMD64','/D_WIN64',
        '/D_WIN32_WINNT=0x0A00',$tools.Ntddi,'/DWINVER=0x0A00',
        '/external:W0',"/external:I$inc\km","/external:I$inc\shared",
        "/Fd$obj\F2fsRo-compile.pdb")
    if ($Analyze) { $opts += @('/analyze','/analyze:external-') }
    $sources = @('f2core','f2lz4','f2zstd','open','query','volume','driver')
    $objects = @()
    foreach ($source in $sources) {
        $inputFile = "$native\$source.c"
        $objects += "$obj\$source.obj"
        Invoke-F2BuildTool $tools.Compiler ($opts + @("/Fo$obj\$source.obj",$inputFile))
    }
    if ($CompileOnly) { return }
    $link = @('/nologo','/driver','/machine:x64','/subsystem:native,10.00','/entry:GsDriverEntry',
        '/nodefaultlib','/dynamicbase','/nxcompat','/guard:cf','/release','/incremental:no',
        '/opt:ref','/opt:icf','/debug:full','/pdbaltpath:%_PDB%','/wx',"/map:$obj\F2fsRo.map",
        "/out:$package\F2fsRo.sys","/pdb:$symbols\F2fsRo.pdb",
        "$lib\ntoskrnl.lib","$lib\hal.lib","$lib\ntstrsafe.lib","$lib\bufferoverflowfastfailk.lib")
    Invoke-F2BuildTool $tools.Linker ($link + $objects)
    $inf = "$package\F2fsRo.inf"
    [IO.File]::WriteAllText($inf, ([IO.File]::ReadAllText("$native\F2fsRo.inf") -replace "\r?\n", [Environment]::NewLine), [Text.Encoding]::ASCII)
    Invoke-F2BuildTool $tools.InfVerif @('/w',$inf)
    Invoke-F2BuildTool $tools.Inf2Cat @("/driver:$package",'/os:10_GE_X64','/uselocaltime')
    Get-FileHash -LiteralPath "$package\F2fsRo.sys",$inf,"$package\F2fsRo.cat" | Format-Table Hash,Path -AutoSize
    Write-Output 'Development package only. No signing, installation or change to the boot configuration.'
}
