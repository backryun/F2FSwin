# SPDX-License-Identifier: GPL-3.0-only
# Run only in the test VM. The fixture is selected by its GPT identity, never by disk number alone.
[CmdletBinding(DefaultParameterSetName='Standard')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'R',
    [switch]$Identify, # Only return the GUIDs of the selected fixture.
    [Parameter(ParameterSetName='Bulk')][switch]$Bulk,
    [Parameter(ParameterSetName='Casefold')][switch]$Casefold,
    [Parameter(ParameterSetName='Xattr')][switch]$Xattr,
    [Parameter(ParameterSetName='Verity')][switch]$Verity,
    [Parameter(ParameterSetName='VerityCorrupt')][switch]$VerityCorrupt,
    [Parameter(ParameterSetName='ReadonlyLayout')][switch]$ReadonlyLayout,
    [Parameter(ParameterSetName='Readonly16')][ValidateSet('Plain','Packed','Conflict')][string]$Readonly16,
    [Parameter(ParameterSetName='PackedSsa')][switch]$PackedSsa,
    [Parameter(ParameterSetName='PackedScattered')][switch]$PackedScattered,
    [Parameter(ParameterSetName='PlainSsa')][switch]$PlainSsa,
    [Parameter(ParameterSetName='Wide')][switch]$Wide,
    [Parameter(ParameterSetName='Combined')][switch]$Combined,
    [Parameter(ParameterSetName='CombinedCorrupt')][switch]$CombinedCorrupt,
    [Parameter(ParameterSetName='Recovery')][switch]$Recovery,
    [Parameter(ParameterSetName='Remount')][switch]$Remount,
    [Parameter(ParameterSetName='Orphans')][ValidateSet('Small','Wide','Conflict')][string]$Orphans,
    [Parameter(ParameterSetName='Replay')][switch]$Replay,
    [Parameter(ParameterSetName='Fsync')][ValidateSet('Small','Wide','BadCrc')][string]$Fsync,
    [Parameter(ParameterSetName='Claims')][ValidateSet('Small','Wide','Conflict')][string]$Claims,
    [Parameter(ParameterSetName='Dirs')][ValidateSet('Small','Wide','Conflict')][string]$Dirs,
    [Parameter(ParameterSetName='Fold')][ValidateSet('Small','Wide','Conflict')][string]$Fold,
    [Parameter(ParameterSetName='EaReplay')][ValidateSet('Small','Wide','Conflict')][string]$EaReplay,
    [Parameter(ParameterSetName='NoInodeCrc')][ValidateSet('Small','Wide','Conflict')][string]$NoInodeCrc,
    [Parameter(ParameterSetName='ReplayConflict')][switch]$ReplayConflict,
    [Parameter(ParameterSetName='Links')][switch]$Links,
    [Parameter(ParameterSetName='Lookup')][switch]$Lookup,
    [Parameter(ParameterSetName='Names')][switch]$Names,
    [Parameter(ParameterSetName='Many')][switch]$Many,
    [Parameter(ParameterSetName='Walk')][switch]$Walk,
    [Parameter(ParameterSetName='Small')][switch]$Small,
    [Parameter(ParameterSetName='LargeNat')][switch]$LargeNat,
    [Parameter(ParameterSetName='Sectors')][ValidateRange(1,6)][int]$SectorCase,
    [Parameter(ParameterSetName='Control')][switch]$WritableBacking,
    [Parameter(ParameterSetName='Clusters')][switch]$Clusters,
    [Parameter(ParameterSetName='Zstd160')][switch]$Zstd160,
    [Parameter(ParameterSetName='ZeroSlots')][switch]$ZeroSlots,
    [Parameter(ParameterSetName='BadClusters')][switch]$BadClusters,
    [Parameter(ParameterSetName='BadLz4Tokens')][switch]$BadLz4Tokens,
    [Parameter(ParameterSetName='Lz4BadHeaders')][switch]$Lz4BadHeaders,
    [Parameter(ParameterSetName='Lz4')][switch]$Lz4,
    [Parameter(ParameterSetName='Lzo')][switch]$Lzo,
    [Parameter(ParameterSetName='Fragmented')][switch]$Fragmented,
    [Parameter(ParameterSetName='ExternalHole')][switch]$ExternalHole,
    [Parameter(ParameterSetName='InodeErrors')][switch]$InodeErrors,
    [Parameter(ParameterSetName='Sample')][switch]$Sample
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
if ($Letter -cnotmatch '^[D-Z]$') { throw 'Use a single uppercase drive letter from D through Z.' }
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if (!$VMId -or $VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId) { throw 'Wrong guest.' }
if ((Get-CimInstance Win32_SystemDriver -Filter "Name='F2FSwin'").State -ne 'Running') { throw 'F2FSwin is not running.' }
$diskId = [guid]'28b3f4d5-fc78-4d7a-8a5f-7c4283f90de5'
$partId = [guid]'cb075c11-9f57-44bb-8f53-c0aa7f6c204c'
$writeProbe = 'tiny.txt'
$diskBytes = 136339456
$partitionBytes = 128MB
if ($Bulk) {
    $diskId = [guid]'2473b92b-c350-4f76-a370-5c505382fecb'
    $partId = [guid]'79747e59-ef95-4a63-9329-39e0aff0135b'
    $diskBytes = 5371011072L
    $partitionBytes = 5GB
    $writeProbe = 'sidecar.bin'
} elseif ($Casefold) {
    $diskId = [guid]'75563867-da13-4f09-bdcc-0a32b7799d7f'
    $partId = [guid]'a64d6dd7-9273-4d71-9b60-4966bdc885a4'
    $writeProbe = 'plain\control.txt'
} elseif ($Xattr) {
    $diskId = [guid]'075bc3e3-1080-4cfb-ab4e-cce035ab48ad'
    $partId = [guid]'cad72fb5-9165-4448-bb08-6e7ccaa725cc'
    $writeProbe = 'plain.txt'
} elseif ($Verity -or $VerityCorrupt) {
    if ($Verity) {
        $diskId = [guid]'db979857-0c11-4295-a807-078f4f004b74'
        $partId = [guid]'49f5a50c-b763-4334-9018-33594409cd0d'
    } else {
        $diskId = [guid]'b07a74ad-9980-4ce2-b54d-453657271e7b'
        $partId = [guid]'707a627d-c711-413e-a6ef-982332410543'
    }
    $writeProbe = 'plain.txt'
} elseif ($Recovery) {
    $diskId = [guid]'01a276df-ca60-7409-b86b-923548ade020'
    $partId = [guid]'01a276df-ca6c-7ce2-afc7-c018acacec4b'
    $writeProbe = 'added.txt'
} elseif ($Remount) {
    $diskId = [guid]'ff77343a-c1f9-41c9-a0d8-08efc16be3b2'
    $partId = [guid]'c4ea135b-113d-417c-8885-ae1bb7f48a11'
    $writeProbe = 'added.txt'
} elseif ($Orphans) {
    switch ($Orphans) {
        'Small' {
            $diskId = [guid]'4959f9cd-4996-490b-9900-eb757dfc75ee'
            $partId = [guid]'51f55abc-e4f1-468f-b8ff-58e640327d9e'
        }
        'Wide' {
            $diskId = [guid]'837a4d05-ef21-4fc1-9203-bff0142787a1'
            $partId = [guid]'24d848ad-d4ff-4805-80f7-58c56bc3537c'
        }
        'Conflict' {
            $diskId = [guid]'a202618a-743c-4f18-a65b-3c5481df0cf9'
            $partId = [guid]'18a92894-03dc-4186-9dde-328721df791e'
        }
    }
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'keep.txt'
} elseif ($NoInodeCrc) {
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    switch ($NoInodeCrc) {
        'Small' {
            $diskId = [guid]'96f25edd-3a9c-400d-9510-fc2bdf4f3f29'
            $partId = [guid]'16b3692f-63e1-4c9b-8e70-b42edad6999b'
        }
        'Wide' {
            $diskId = [guid]'6fe160ce-54eb-46f9-bad1-1882e125713f'
            $partId = [guid]'b3635fea-aaa4-4f42-9888-76c4316d726b'
            $diskBytes = 539320320L
            $partitionBytes = 512MB
        }
        'Conflict' {
            $diskId = [guid]'e752517c-a846-465d-a6ab-984289eb3c6a'
            $partId = [guid]'dbc0fa01-b20a-488a-91a1-823272fc7bb9'
        }
    }
    $writeProbe = 'grow.bin'
} elseif ($EaReplay) {
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    switch ($EaReplay) {
        'Small' {
            $diskId = [guid]'a60e9997-1d05-4b5c-8152-be80ef5e07c2'
            $partId = [guid]'dd0ed8c0-1f85-4740-a368-d133b6add623'
        }
        'Wide' {
            $diskId = [guid]'1cccc1e2-5c25-4a6c-8111-c59fd491e695'
            $partId = [guid]'f7a24bef-a26d-445f-b024-103252eaac43'
            $diskBytes = 539320320L
            $partitionBytes = 512MB
        }
        'Conflict' {
            $diskId = [guid]'b411443b-c7ec-4cc2-9a37-0e20e38f780c'
            $partId = [guid]'4baf2dcc-6964-40f8-8a6c-5e98fa76ba0a'
        }
    }
    $writeProbe = 'update.txt'
} elseif ($Fold) {
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    switch ($Fold) {
        'Small' {
            $diskId = [guid]'8374758c-93f9-41bd-b44a-5b1421e74465'
            $partId = [guid]'e2d70c1d-24ec-4499-89cd-4e4fe3827d5a'
        }
        'Wide' {
            $diskId = [guid]'84253d2b-b124-474c-95f7-729b17bfbfcd'
            $partId = [guid]'70f2e846-478d-4118-a298-6763db67cb61'
            $diskBytes = 539320320L
            $partitionBytes = 512MB
        }
        'Conflict' {
            $diskId = [guid]'a6d923b5-0750-4faf-a4c6-3cfe8a971047'
            $partId = [guid]'28bfe459-5573-4ce8-b25f-291ca26686ef'
        }
    }
    $writeProbe = 'many\Replace.txt'
} elseif ($Dirs) {
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    switch ($Dirs) {
        'Small' {
            $diskId = [guid]'b220092b-3e5c-4326-86aa-7a405b15348d'
            $partId = [guid]'f7564138-8b05-4def-91f6-86516600671a'
        }
        'Wide' {
            $diskId = [guid]'05e5b933-5cb9-4ad9-94c3-c64490ccbc05'
            $partId = [guid]'3c46ca32-a110-4d63-99aa-6879fc1a7dbc'
            $diskBytes = 539320320L
            $partitionBytes = 512MB
        }
        'Conflict' {
            $diskId = [guid]'b81fbab6-a87d-4cab-9b5e-f48f3bab5af6'
            $partId = [guid]'f5d21e09-332c-4c0f-bd59-2b956323d7e3'
        }
    }
    $writeProbe = 'many\replace.txt'
} elseif ($Claims) {
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    switch ($Claims) {
        'Small' {
            $diskId = [guid]'385f5b90-e7b4-44dc-9be9-87fd10a6f253'
            $partId = [guid]'96ef478f-9076-40a3-bd4a-f70b33a5bf36'
        }
        'Wide' {
            $diskId = [guid]'a2f7161a-c419-4c45-bb13-e79d8e115c7e'
            $partId = [guid]'72df46f5-6401-4e39-bad0-fde52fe75c3e'
            $diskBytes = 539320320L
            $partitionBytes = 512MB
        }
        'Conflict' {
            $diskId = [guid]'6b9d0395-50f3-447a-aa18-269891f92c64'
            $partId = [guid]'099545ef-61ef-4726-a2eb-b002e2aa3cfc'
        }
    }
    $writeProbe = 'bulk.bin'
} elseif ($Fsync) {
    switch ($Fsync) {
        'Small' {
            $diskId = [guid]'398fdf01-db5b-46aa-9619-cc91bf8ded34'
            $partId = [guid]'377d022e-f252-467c-a095-6db3383a99d4'
        }
        'Wide' {
            $diskId = [guid]'c8656551-e792-41c8-bf67-718f14c71237'
            $partId = [guid]'364f80d2-5989-4d98-8719-c43bd1153e94'
        }
        'BadCrc' {
            $diskId = [guid]'ee4ba0c0-60a1-49cb-973f-3f9cbb145696'
            $partId = [guid]'6cf07592-4010-49b6-b052-c19edb905dc3'
        }
    }
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'added.bin'
} elseif ($Replay -or $ReplayConflict) {
    $diskId = [guid]'be483fed-9679-42d8-9665-06e082c9044f'
    $partId = [guid]'48cf1b03-4e71-4765-83bf-7510d4ab37be'
    if ($ReplayConflict) {
        $diskId = [guid]'46a0aca8-55bd-47a4-8ef5-1f935942b1bc'
        $partId = [guid]'d71f2965-657d-44d5-9256-03953de08158'
    }
    $writeProbe = 'sub\replace.txt'
} elseif ($ReadonlyLayout) {
    $diskId = [guid]'8a6c813b-a026-49ef-bd8e-1902e7429bf2'
    $partId = [guid]'e39d9700-09b4-4183-a558-40cd9012b0e9'
    $writeProbe = 'short.txt'
} elseif ($Readonly16) {
    switch ($Readonly16) {
        'Plain' {
            $diskId = [guid]'9f767d0d-562e-44e7-82ba-389d8074b15f'
            $partId = [guid]'c9a0ee91-0efd-42c2-94e5-a9c10fde0060'
        }
        'Packed' {
            $diskId = [guid]'0a5db71d-b6c4-423c-a9bc-3b67adab8d30'
            $partId = [guid]'0c55ef6d-3b19-409f-b1ab-427d7e5f36b1'
        }
        'Conflict' {
            $diskId = [guid]'6141dd2e-7ac6-44be-9dea-bdd11b925ccd'
            $partId = [guid]'c18f4757-9318-4cab-a3b9-a1245b13e261'
        }
    }
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'short.txt'
} elseif ($PackedSsa -or $PlainSsa -or $PackedScattered) {
    if ($PackedScattered) {
        $diskId = [guid]'0b4fe98d-4131-46e6-b7b5-76fb93e0c27e'
        $partId = [guid]'95f0eaa1-cf9c-48c6-9dfb-a93454834094'
    } elseif ($PlainSsa) {
        $diskId = [guid]'0efaabd5-99a5-4cc8-85e4-d9da7b8b4681'
        $partId = [guid]'59d70a73-6951-433c-9d7f-ab6effa163c6'
    } else {
        $diskId = [guid]'e54b0896-217c-4cd3-9096-613e5445b9d5'
        $partId = [guid]'bcd0a340-79cf-4226-ba40-f39dcc7263f2'
    }
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'short.txt'
} elseif ($Wide -or $Combined -or $CombinedCorrupt) {
    if ($CombinedCorrupt) {
        $diskId = [guid]'b8bc32e5-e59a-4159-8db0-bdbe66f1b8d1'
        $partId = [guid]'0158c295-2b52-4864-b41f-b2262d91c800'
    } elseif ($Combined) {
        $diskId = [guid]'6f223b27-f9f4-400c-894c-88dfe5786163'
        $partId = [guid]'8019b342-b03d-43dc-bae6-0b946d2d73be'
    } else {
        $diskId = [guid]'7d511115-2a1d-4ddf-a5fe-91ad903d4b4d'
        $partId = [guid]'72fac1a0-9f20-4a39-8c4d-42654f63b767'
    }
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'plain.txt'
} elseif ($SectorCase) {
    $diskId = [guid]"af7ea0b2-34ec-4d99-897c-1534afa3210$SectorCase"
    $partId = [guid]"f682eea8-8115-4f39-bce4-22db174d651$SectorCase"
    $diskBytes = 258MB
    $partitionBytes = 256MB
    $writeProbe = 'probe.bin'
} elseif ($LargeNat) {
    $diskId = [guid]'5e075314-abda-430e-a5e8-a83ea4939224'
    $partId = [guid]'66d9a4ae-003d-4170-a163-3a9d4b899361'
    $diskBytes = 320GB + 2MB
    $partitionBytes = 320GB
    $writeProbe = 'after.bin'
} elseif ($Small) {
    $diskId = [guid]'6245aab3-26d7-4ce4-986a-d710243f0875'
    $partId = [guid]'ddef4d0c-954c-42ac-8f59-69a70a3241f0'
    $writeProbe = 'small\item-0000.bin'
} elseif ($Walk) {
    $diskId = [guid]'2853ae00-e39a-4750-acc5-6d0be5dd4cb9'
    $partId = [guid]'eee6c663-a387-4ef4-8263-161ae7415c92'
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'shared.bin'
} elseif ($Many) {
    $diskId = [guid]'2621854e-4b38-41ab-a851-0b26de98de26'
    $partId = [guid]'ed6208b6-8e87-4448-a511-bb507dc66de2'
    $diskBytes = 270950400L
    $partitionBytes = 256MB
    $writeProbe = 'shared.bin'
} elseif ($Lookup) {
    $diskId = [guid]'bf4491d3-4d4c-4303-b78a-747935600ad9'
    $partId = [guid]'12713ce5-4db3-4404-b092-036d91afc86a'
    $writeProbe = 'shared.bin'
} elseif ($Links) {
    $diskId = [guid]'7bf6d25e-4808-4106-8d0c-7d2e61b95137'
    $partId = [guid]'aad0b984-5ab6-48ca-9f82-58d6c3fb518d'
    $writeProbe = 'data.bin'
} elseif ($ExternalHole) {
    $diskId = [guid]'365c68e6-cca0-45d3-924b-ed812f7a39d5'
    $partId = [guid]'04c49785-8e25-41b3-9558-9cb2b6c18241'
    $writeProbe = 'hello.txt'
} elseif ($Fragmented) {
    $diskId = [guid]'6a0f6cea-7917-41bc-b2b6-6db3f67afb96'
    $partId = [guid]'e68bec5e-e86e-42c1-b17a-fbfd031aee0e'
    $writeProbe = 'hello.txt'
} elseif ($Names) {
    $diskId = [guid]'8f8d4628-57cc-45a2-a343-6c18ac4cf212'
    $partId = [guid]'3dd445dd-314e-490b-84b4-c64f13c9a917'
    $writeProbe = 'odd\plain.txt'
} elseif ($InodeErrors) {
    $diskId = [guid]'4e8812ac-e566-4927-97f9-c684e1d0c188'
    $partId = [guid]'56b9f907-0d30-470f-b252-eca50da3d985'
    $writeProbe = 'hello.txt'
} elseif ($Sample) {
    $diskId = [guid]'3efb2aea-86ba-4dfa-8d96-79820e817e64'
    $partId = [guid]'f71410c5-68c4-4ef2-b301-d3334604176c'
    $writeProbe = 'hello.txt'
} elseif ($Clusters) {
    $diskId = [guid]'9d3b15ab-d1a4-411b-92d7-679f209c9d3d'
    $partId = [guid]'983cb507-18e3-447a-a932-cfd00e0cccc4'
} elseif ($Zstd160) {
    $diskId = [guid]'63dec329-cfae-4e0e-a22b-3f0d32d81313'
    $partId = [guid]'f90d51d5-a6a7-4d04-b953-97e84c51698f'
} elseif ($ZeroSlots) {
    $diskId = [guid]'98eba1d4-c4fb-4e74-bf19-c2c916e52048'
    $partId = [guid]'281dcb18-4437-427d-8c02-c9c74e010c8c'
} elseif ($BadClusters) {
    $diskId = [guid]'f10144aa-0674-49f0-83c9-c7dcc09995e5'
    $partId = [guid]'ca90fa1f-0fe7-4a31-bc6c-c2f13ad9c099'
} elseif ($BadLz4Tokens) {
    $diskId = [guid]'33295919-f104-4739-a8ab-ba1be59c5ea6'
    $partId = [guid]'55136dda-2f21-4f27-b786-fa0edb0a6cf8'
} elseif ($Lz4BadHeaders) {
    $diskId = [guid]'7922b212-8a72-4fba-8562-025d9a705997'
    $partId = [guid]'3ef882da-55da-4dc5-9ccc-c05565ea30f5'
} elseif ($Lz4) {
    $diskId = [guid]'f44a63bd-26ab-4918-be54-0d84fe36d7dc'
    $partId = [guid]'4d00cbf4-529f-4a8c-a3ca-63190b48d317'
} elseif ($Lzo) {
    $diskId = [guid]'9a790742-0c44-412d-9cc1-e6e3e0ba1cbd'
    $partId = [guid]'93c57e6d-4ece-4b10-954e-12eabc310819'
} elseif ($WritableBacking) {
    $diskId = [guid]'09f9339e-0e98-49c0-af3d-ff80e7fce1bb'
    $partId = [guid]'96c310cc-2cfb-401c-85b4-e953d30ffe08'
}
if ($Identify) { return [pscustomobject]@{ Disk = $diskId; Partition = $partId } }
$disk = @(Get-Disk | Where-Object { $_.PartitionStyle -eq 'GPT' -and $_.Guid -and
    [guid]$_.Guid -eq $diskId })
if ($disk.Count -ne 1 -or $disk[0].IsBoot -or $disk[0].IsSystem -or $disk[0].Size -ne $diskBytes) {
    throw 'The expected disposable GPT test disk was not found.'
}
$part = @(Get-Partition -DiskNumber $disk[0].Number | Where-Object {
    $_.Guid -and [guid]$_.Guid -eq $partId
})
if ($part.Count -ne 1 -or $part[0].Offset -ne 1048576 -or $part[0].Size -ne $partitionBytes -or
    $part[0].IsReadOnly -ne (!$WritableBacking) -or ($WritableBacking -and $disk[0].IsReadOnly) -or
    $part[0].IsSystem -or $part[0].IsBoot) {
    throw 'Wrong partition identity, offset, length or read-only status.'
}
$part = $part[0]
$root = $Letter + ':\'
if ($part.DriveLetter -ne $Letter) {
    if ([int]$part.DriveLetter -ne 0) { throw 'Fixture already has another drive letter.' }
    if ([IO.Directory]::GetLogicalDrives() -contains $root -or (Get-PSDrive -Name $Letter -ErrorAction SilentlyContinue)) {
        throw 'Requested drive letter already in use.'
    }
    Add-PartitionAccessPath -InputObject $part -AccessPath $root -ErrorAction Stop
}
$check = Get-Partition -DriveLetter $Letter
if ([guid]$check.Guid -ne [guid]$part.Guid -or $check.DiskNumber -ne $part.DiskNumber) { throw 'Drive mapping changed.' }
$drive = [IO.DriveInfo]::new($root)
if ($ReplayConflict -or $Readonly16 -eq 'Conflict' -or $Orphans -eq 'Conflict' -or
    $Fsync -eq 'BadCrc' -or $Claims -eq 'Conflict' -or $Dirs -eq 'Conflict' -or
    $Fold -eq 'Conflict' -or $EaReplay -eq 'Conflict' -or $NoInodeCrc -eq 'Conflict') {
    # Probe the filesystem after identifying the test partition. A missing
    # drive or a stopped service must never count as a rejected mount.
    if (!('F2RejectedMountProbe' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class F2RejectedMountProbe {
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool GetVolumeInformation(string root, IntPtr label, int capacity,
        IntPtr serial, IntPtr maximum, IntPtr flags, IntPtr fs, int size);
    public static int Probe(string root) {
        return GetVolumeInformation(root, IntPtr.Zero, 0, IntPtr.Zero, IntPtr.Zero,
            IntPtr.Zero, IntPtr.Zero, 0) ? 0 : Marshal.GetLastWin32Error();
    }
}
'@
    }
    foreach ($attempt in 1,2) {
        # Other programs look at a new drive letter too. While one of them has the
        # raw volume open, Windows answers with ERROR_INVALID_PARAMETER.
        $limit = [Diagnostics.Stopwatch]::StartNew()
        do { $code = [F2RejectedMountProbe]::Probe($root) } while ($code -eq 87 -and $limit.Elapsed.TotalSeconds -lt 10)
        $expected = if ($Fold -eq 'Conflict') { 50 } # ERROR_NOT_SUPPORTED
                    elseif ($Claims -eq 'Conflict' -or $Dirs -eq 'Conflict' -or
                            $EaReplay -eq 'Conflict' -or $NoInodeCrc -eq 'Conflict') { 1393 }
                    else { 1005,1393 }
        if ($code -notin $expected) {
            throw "Unexpected mount result $code"
        }
        if ((Get-CimInstance Win32_SystemDriver -Filter "Name='F2FSwin'").State -ne 'Running' -or
            [guid](Get-Partition -DriveLetter $Letter).Guid -ne $partId) { throw 'Lost test volume or service.' }
        "PASS rejected damaged volume, attempt $attempt, Win32 $code"
    }
    return
}
if ($drive.DriveFormat -cne 'F2FS') { throw ('Unexpected filesystem: ' + $drive.DriveFormat) }
# Request write access on an existing file only. No creation, truncation, deletion or actual write.
$stream = $null
$refused = 0
try {
    $stream = [IO.File]::Open(($root+$writeProbe), [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
} catch {
    $code = $_.Exception.GetBaseException().HResult -band 65535
    if ($code -notin 5,19) { throw }
    $refused = $code
} finally {
    if ($stream) { $stream.Dispose() }
}
if (!$refused) { throw 'Unexpectedly granted write access.' }
[pscustomobject]@{
    Root = $root
    FileSystem = $drive.DriveFormat
    Label = $drive.VolumeLabel
    PartitionGuid = $part.Guid
    DiskReadOnly = $disk[0].IsReadOnly
    PartitionReadOnly = $part.IsReadOnly
    WriteOpenDeniedWin32 = $refused
}
