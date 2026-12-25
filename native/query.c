/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

static BOOLEAN
ReservedName(PCWCH name, ULONG chars)
{
    static const UNICODE_STRING names[] = {
        RTL_CONSTANT_STRING(L"CON"), RTL_CONSTANT_STRING(L"PRN"),
        RTL_CONSTANT_STRING(L"AUX"), RTL_CONSTANT_STRING(L"NUL"),
        RTL_CONSTANT_STRING(L"CONIN$"), RTL_CONSTANT_STRING(L"CONOUT$"),
        RTL_CONSTANT_STRING(L"CLOCK$")
    };
    UNICODE_STRING stem;
    ULONG end = 0;

    while (end < chars && name[end] != L'.')
        ++end;
    while (end != 0 && name[end - 1] == L' ')
        --end;

    stem.Buffer = (PWCH)name;
    stem.Length = (USHORT)(end * sizeof(WCHAR));
    stem.MaximumLength = stem.Length;
    for (ULONG i = 0; i < RTL_NUMBER_OF(names); ++i)
        if (RtlEqualUnicodeString(&stem, &names[i], TRUE))
            return TRUE;

    if (end == 4) {
        static const UNICODE_STRING com = RTL_CONSTANT_STRING(L"COM");
        static const UNICODE_STRING lpt = RTL_CONSTANT_STRING(L"LPT");
        WCHAR digit = name[3];
        stem.Length = 3 * sizeof(WCHAR);
        return (BOOLEAN)(((digit >= L'0' && digit <= L'9') ||
                          digit == 0x00B9 || digit == 0x00B2 || digit == 0x00B3) &&
                         (RtlEqualUnicodeString(&stem, &com, TRUE) ||
                          RtlEqualUnicodeString(&stem, &lpt, TRUE)));
    }
    return FALSE;
}

/* Represent each byte Windows cannot show as U+F000 plus its value. This
 * covers forbidden characters, invalid UTF-8 and any substitutes already
 * on disk, so two different names never look alike. The result has at most
 * one WCHAR per input byte. */
static ULONG Substitute(const F2_ENTRY *entry, PWCHAR out)
{
    ULONG chars = 0;
    for (ULONG i = 0; i < entry->length;) {
        uint32_t cp = 0;
        ULONG n = f2_decode_utf8(entry->name + i, entry->length - i, &cp);
        if (!n || F2Forbidden(cp) || F2_IS_SUBSTITUTE(cp)) {
            ULONG end = i + (n ? n : 1);
            while (i < end) out[chars++] = (WCHAR)(F2_NAME_SUBSTITUTE + entry->name[i++]);
            continue;
        }
        if (cp >= 0x10000) {
            out[chars++] = (WCHAR)(0xD800 + ((cp - 0x10000) >> 10));
            cp = 0xDC00 + ((cp - 0x10000) & 0x3FF);
        }
        out[chars++] = (WCHAR)cp;
        i += n;
    }
    return chars;
}

NTSTATUS
F2DecodeName(const F2_ENTRY *entry, UNICODE_STRING *name)
{
    ULONG bytes = 0;
    ULONG chars;

    name->Length = 0;
    if (entry->length == 0 || entry->length > F2_NAME_MAX || name->Buffer == NULL ||
        name->MaximumLength < F2_NAME_MAX * sizeof(WCHAR))
        return STATUS_OBJECT_NAME_INVALID;
    /* The parser returns none of these. They are not names on Linux either. */
    if ((entry->length == 1 && entry->name[0] == '.') ||
        (entry->length == 2 && entry->name[0] == '.' && entry->name[1] == '.'))
        return STATUS_OBJECT_NAME_INVALID;
    for (ULONG i = 0; i < entry->length; ++i)
        if (!entry->name[i] || entry->name[i] == '/') return STATUS_OBJECT_NAME_INVALID;

    /* STATUS_SOME_NOT_MAPPED is success by NT_SUCCESS but substitutes U+FFFD. */
    BOOLEAN plain = RtlUTF8ToUnicodeN(name->Buffer, name->MaximumLength, &bytes,
                                      (PCCH)entry->name, entry->length) == STATUS_SUCCESS;
    chars = bytes / sizeof(WCHAR);
    for (ULONG i = 0; plain && i < chars; ++i)
        plain = !F2Forbidden(name->Buffer[i]) && !F2_IS_SUBSTITUTE(name->Buffer[i]);
    if (!plain) chars = Substitute(entry, name->Buffer);

    /* Win32 strips a final dot or space. The third character of a device
     * name is always an ASCII letter. Replacing it is enough. */
    if (name->Buffer[chars - 1] == L'.' || name->Buffer[chars - 1] == L' ')
        name->Buffer[chars - 1] += F2_NAME_SUBSTITUTE;
    if (ReservedName(name->Buffer, chars))
        name->Buffer[2] += F2_NAME_SUBSTITUTE;

    name->Length = (USHORT)(chars * sizeof(WCHAR));
    return STATUS_SUCCESS;
}

ULONG F2EncodeName(PCUNICODE_STRING name, PUCHAR raw)
{
    ULONG units = name->Length / sizeof(WCHAR), used = 0;
    for (ULONG i = 0; i < units;) {
        if (F2_IS_SUBSTITUTE(name->Buffer[i])) {
            if (used == F2_NAME_MAX) return 0;
            raw[used++] = (UCHAR)name->Buffer[i++];
            continue;
        }
        ULONG start = i, bytes = 0;
        while (i < units && !F2_IS_SUBSTITUTE(name->Buffer[i])) ++i;
        if (used == F2_NAME_MAX ||
            RtlUnicodeToUTF8N((PCHAR)raw + used, F2_NAME_MAX - used, &bytes, name->Buffer + start,
                              (i - start) * sizeof(WCHAR)) != STATUS_SUCCESS) return 0;
        used += bytes;
    }
    return used;
}

static LARGE_INTEGER
FileTime(int64_t unixTicks)
{
    LARGE_INTEGER result;
    result.QuadPart = unixTicks + 116444736000000000LL;
    return result;
}

static void
BasicInfo(const F2_VCB *v, FILE_BASIC_INFORMATION *info, const F2_NODE *node)
{
    info->CreationTime = FileTime(node->birth);
    info->LastAccessTime = FileTime(node->atime);
    info->LastWriteTime = FileTime(node->mtime);
    info->ChangeTime = FileTime(node->ctime);
    info->FileAttributes = !v->Writable || F2IsReadOnly(node) ? FILE_ATTRIBUTE_READONLY : 0;
    if (node->kind == F2_FILE && node->sparse)
        info->FileAttributes |= FILE_ATTRIBUTE_SPARSE_FILE;
    if (node->kind == F2_DIR)
        info->FileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
    if (node->kind == F2_SYMLINK)
        info->FileAttributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    if (!info->FileAttributes) info->FileAttributes = FILE_ATTRIBUTE_NORMAL;
}

static LONGLONG
FileSize(const F2_NODE *node)
{
    return node->kind == F2_DIR || node->kind == F2_SYMLINK ? 0 : (LONGLONG)node->size;
}

static LONGLONG
AllocationSize(const F2_NODE *node, ULONG blockSize)
{
    return (FileSize(node) + blockSize - 1) & ~((LONGLONG)blockSize - 1);
}

static BOOLEAN
ValidLogicalSector(ULONG bytes)
{
    return bytes >= 512 && bytes <= F2_BLOCK && (bytes & (bytes - 1)) == 0;
}

/* Mount and verify run at PASSIVE_LEVEL. Ordinary volume queries only
 * read the committed snapshot and never send I/O down the storage stack. */
NTSTATUS
F2GetSectors(PDEVICE_OBJECT target, PFILE_FS_SECTOR_SIZE_INFORMATION result)
{
    FILE_FS_SECTOR_SIZE_INFORMATION info = {0};
    NTSTATUS status = FsRtlGetSectorSizeInformation(target, &info);
    if (status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED ||
        status == STATUS_NOT_IMPLEMENTED) {
        /* The device object may still have its creation-time default
         * (512 even on 4Kn). Use it only if the query is unsupported. */
        RtlZeroMemory(&info, sizeof(info));
        info.LogicalBytesPerSector = target->SectorSize ? target->SectorSize : 512;
        info.PhysicalBytesPerSectorForAtomicity = info.LogicalBytesPerSector;
        info.PhysicalBytesPerSectorForPerformance = info.LogicalBytesPerSector;
        info.ByteOffsetForSectorAlignment = SSINFO_OFFSET_UNKNOWN;
        info.ByteOffsetForPartitionAlignment = SSINFO_OFFSET_UNKNOWN;
    } else if (!NT_SUCCESS(status)) {
        return status;
    }

    ULONG logical = info.LogicalBytesPerSector;
    ULONG atomic = info.PhysicalBytesPerSectorForAtomicity;
    ULONG performance = info.PhysicalBytesPerSectorForPerformance;
    if (!ValidLogicalSector(logical) ||
        atomic < logical || (atomic & (atomic - 1)) != 0 ||
        performance < logical || (performance & (performance - 1)) != 0)
        return STATUS_BAD_DEVICE_TYPE;

    /* FsRtl leaves the filesystem-specific field to us. All lower reads
     * use a page-aligned buffer in multiples of the 4 KiB transfer unit. */
    info.FileSystemEffectivePhysicalBytesPerSectorForAtomicity = min(atomic, F2_BLOCK);
    *result = info;
    return STATUS_SUCCESS;
}

static ULONG
FileMode(const FILE_OBJECT *file)
{
    ULONG mode = 0;
    if (BooleanFlagOn(file->Flags, FO_SYNCHRONOUS_IO))
        mode |= BooleanFlagOn(file->Flags, FO_ALERTABLE_IO) ?
            FILE_SYNCHRONOUS_IO_ALERT : FILE_SYNCHRONOUS_IO_NONALERT;
    if (BooleanFlagOn(file->Flags, FO_NO_INTERMEDIATE_BUFFERING))
        mode |= FILE_NO_INTERMEDIATE_BUFFERING;
    if (BooleanFlagOn(file->Flags, FO_SEQUENTIAL_ONLY))
        mode |= FILE_SEQUENTIAL_ONLY;
    if (BooleanFlagOn(file->Flags, FO_RANDOM_ACCESS))
        mode |= FILE_RANDOM_ACCESS;
    return mode;
}

static void
StoreId128(PVOID buffer, ULONG ino)
{
    FILE_ID_128 id = {0};
    RtlCopyMemory(id.Identifier, &ino, sizeof(ino));
    RtlCopyMemory(buffer, &id, sizeof(id));
}

/* Variable-tail query structures carry the full name length when the caller's
 * buffer can only hold a prefix. Never return a partial UTF-16 code point. */
static NTSTATUS
CopyName(PVOID buffer, ULONG header, ULONG capacity, PCWCH name, ULONG length, PULONG_PTR written)
{
    ULONG copied = min(length, (capacity - header) & ~1u);
    if (copied != length && copied != 0) {
        WCHAR last = name[copied / sizeof(WCHAR) - 1];
        if (last >= 0xD800 && last <= 0xDBFF)
            copied -= sizeof(WCHAR);
    }
    if (copied != 0)
        RtlCopyMemory((PUCHAR)buffer + header, name, copied);
    *written = (ULONG_PTR)header + copied;
    return copied == length ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}

#define F2_FIXED(T, p) \
    T *p = (T *)buffer; \
    if (size < sizeof(T)) return STATUS_INFO_LENGTH_MISMATCH; \
    RtlZeroMemory(p, sizeof(T)); \
    *written = sizeof(T)

#define F2_TAIL(T, p, field) \
    T *p = (T *)buffer; \
    ULONG header = FIELD_OFFSET(T, field); \
    if (size < header) return STATUS_INFO_LENGTH_MISMATCH; \
    RtlZeroMemory(p, header)

static void
StandardInfo(FILE_STANDARD_INFORMATION *info, const F2_CCB *ccb, const F2_NODE *node, const F2_VOLUME *fs)
{
    info->AllocationSize.QuadPart = ccb->Volume ? (LONGLONG)fs->bytes : AllocationSize(node, fs->block_size);
    info->EndOfFile.QuadPart = ccb->Volume ? (LONGLONG)fs->bytes : FileSize(node);
    info->NumberOfLinks = ccb->Volume ? 1 : node->links;
    info->Directory = (BOOLEAN)(!ccb->Volume && (node->kind == F2_DIR || ccb->LinkDirectory));
    info->DeletePending = ccb->Fcb->DeletePending;
}

NTSTATUS
F2QueryFile(F2_VCB *v, PIRP irp, F2_CCB *ccb, PFILE_OBJECT file, FILE_INFORMATION_CLASS type,
            PVOID buffer, ULONG size, PULONG_PTR written)
{
    static const UNICODE_STRING dataStream = RTL_CONSTANT_STRING(L"::$DATA");
    const F2_NODE *node;
    FILE_BASIC_INFORMATION basic = {0};
    FILE_STANDARD_INFORMATION standard = {0};
    ULONG fileId;

    *written = 0;
    if (file == NULL || ccb == NULL || (ccb->Fcb == NULL && !ccb->Volume))
        return STATUS_INVALID_PARAMETER;
    if (buffer == NULL || size == 0)
        return STATUS_INFO_LENGTH_MISMATCH;

    node = ccb->Volume ? &v->Fs.root : &ccb->Fcb->Node;
    fileId = ccb->Volume ? 0 : node->ino;
    BasicInfo(v, &basic, node);
    if (ccb->LinkDirectory) basic.FileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
    if (ccb->Volume)
        basic.FileAttributes = v->Writable ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY;
    StandardInfo(&standard, ccb, node, &v->Fs);

    switch (type) {
    case FileBasicInformation: {
        F2_FIXED(FILE_BASIC_INFORMATION, out);
        *out = basic;
        break;
    }
    case FileStandardInformation: {
        F2_FIXED(FILE_STANDARD_INFORMATION, out);
        *out = standard;
        break;
    }
    case FileStandardLinkInformation: {
        F2_FIXED(FILE_STANDARD_LINK_INFORMATION, out);
        out->NumberOfAccessibleLinks = standard.NumberOfLinks;
        out->TotalNumberOfLinks = standard.NumberOfLinks;
        out->Directory = standard.Directory;
        break;
    }
    case FileInternalInformation: {
        F2_FIXED(FILE_INTERNAL_INFORMATION, out);
        out->IndexNumber.QuadPart = fileId;
        break;
    }
    case FilePositionInformation: {
        F2_FIXED(FILE_POSITION_INFORMATION, out);
        out->CurrentByteOffset = file->CurrentByteOffset;
        break;
    }
    case FileEaInformation: {
        if (size < sizeof(FILE_EA_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        PFILE_EA_INFORMATION out = buffer;
        out->EaSize = 0;
        if (!ccb->Volume) {
            NTSTATUS status = F2EaSize(v, node, &out->EaSize);
            if (!NT_SUCCESS(status)) return status;
        }
        *written = sizeof(*out);
        break;
    }
    case FileModeInformation: {
        F2_FIXED(FILE_MODE_INFORMATION, out);
        out->Mode = FileMode(file);
        break;
    }
    case FileAccessInformation: {
        F2_FIXED(FILE_ACCESS_INFORMATION, out);
        out->AccessFlags = ccb->Access;
        break;
    }
    case FileAlignmentInformation: {
        F2_FIXED(FILE_ALIGNMENT_INFORMATION, out);
        out->AlignmentRequirement = v->Target->AlignmentRequirement;
        break;
    }
    case FileAttributeTagInformation: {
        F2_FIXED(FILE_ATTRIBUTE_TAG_INFORMATION, out);
        out->FileAttributes = basic.FileAttributes;
        if (node->kind == F2_SYMLINK) out->ReparseTag = IO_REPARSE_TAG_SYMLINK;
        break;
    }
    case FileIsRemoteDeviceInformation: {
        F2_FIXED(FILE_IS_REMOTE_DEVICE_INFORMATION, out);
        out->IsRemote = FALSE;
        break;
    }
    case FileHardLinkInformation:
    case FileHardLinkFullIdInformation:
        if (ccb->Volume) return STATUS_INVALID_PARAMETER;
        return F2QueryLinks(v, irp, ccb, type == FileHardLinkFullIdInformation, buffer, size, written);
    case FileNameInformation:
    case FileNormalizedNameInformation: {
        F2_TAIL(FILE_NAME_INFORMATION, out, FileName);
        out->FileNameLength = ccb->Name.Length;
        return CopyName(out, header, size, ccb->Name.Buffer, ccb->Name.Length, written);
    }
    case FileAllInformation: {
        F2_TAIL(FILE_ALL_INFORMATION, out, NameInformation.FileName);
        if (!ccb->Volume) {
            NTSTATUS status = F2EaSize(v, node, &out->EaInformation.EaSize);
            if (!NT_SUCCESS(status)) return status;
        }
        out->BasicInformation = basic;
        out->StandardInformation = standard;
        out->InternalInformation.IndexNumber.QuadPart = fileId;
        out->AccessInformation.AccessFlags = ccb->Access;
        out->PositionInformation.CurrentByteOffset = file->CurrentByteOffset;
        out->ModeInformation.Mode = FileMode(file);
        out->AlignmentInformation.AlignmentRequirement = v->Target->AlignmentRequirement;
        out->NameInformation.FileNameLength = ccb->Name.Length;
        return CopyName(out, header, size, ccb->Name.Buffer, ccb->Name.Length, written);
    }
    case FileNetworkOpenInformation: {
        F2_FIXED(FILE_NETWORK_OPEN_INFORMATION, out);
        out->CreationTime = basic.CreationTime;
        out->LastAccessTime = basic.LastAccessTime;
        out->LastWriteTime = basic.LastWriteTime;
        out->ChangeTime = basic.ChangeTime;
        out->AllocationSize = standard.AllocationSize;
        out->EndOfFile = standard.EndOfFile;
        out->FileAttributes = basic.FileAttributes;
        break;
    }
    case FileStatInformation:
    case FileStatLxInformation: {
        /* The WDK defines FileStatInformation as the prefix ending at
         * EffectiveAccess. Leave the Linux fields absent on raw handles. */
        C_ASSERT(sizeof(FILE_STAT_INFORMATION) == FIELD_OFFSET(FILE_STAT_LX_INFORMATION, LxFlags));
        ULONG required = type == FileStatInformation ?
                         sizeof(FILE_STAT_INFORMATION) : sizeof(FILE_STAT_LX_INFORMATION);
        if (size < required) return STATUS_INFO_LENGTH_MISMATCH;
        FILE_STAT_LX_INFORMATION info = {0};
        PFILE_STAT_LX_INFORMATION out = &info;
        out->FileId.QuadPart = fileId;
        out->CreationTime = basic.CreationTime;
        out->LastAccessTime = basic.LastAccessTime;
        out->LastWriteTime = basic.LastWriteTime;
        out->ChangeTime = basic.ChangeTime;
        out->AllocationSize = standard.AllocationSize;
        out->EndOfFile = standard.EndOfFile;
        out->FileAttributes = basic.FileAttributes;
        out->NumberOfLinks = standard.NumberOfLinks;
        if (node->kind == F2_SYMLINK) out->ReparseTag = IO_REPARSE_TAG_SYMLINK;
        out->EffectiveAccess = ccb->Access;
        if (type == FileStatLxInformation && !ccb->Volume) {
            out->LxFlags = LX_FILE_METADATA_HAS_UID | LX_FILE_METADATA_HAS_GID | LX_FILE_METADATA_HAS_MODE;
            if (node->kind == F2_DIR && !node->casefold)
                out->LxFlags |= LX_FILE_CASE_SENSITIVE_DIR;
            out->LxUid = node->uid;
            out->LxGid = node->gid;
            out->LxMode = node->mode;
        }
        RtlCopyMemory(buffer, &info, required);
        *written = required;
        break;
    }
#if NTDDI_VERSION >= NTDDI_WIN11_ZN
    case FileStatBasicInformation: {
        F2_FIXED(FILE_STAT_BASIC_INFORMATION, out);
        out->FileId.QuadPart = fileId;
        out->CreationTime = basic.CreationTime;
        out->LastAccessTime = basic.LastAccessTime;
        out->LastWriteTime = basic.LastWriteTime;
        out->ChangeTime = basic.ChangeTime;
        out->AllocationSize = standard.AllocationSize;
        out->EndOfFile = standard.EndOfFile;
        out->FileAttributes = basic.FileAttributes;
        out->NumberOfLinks = standard.NumberOfLinks;
        if (node->kind == F2_SYMLINK) out->ReparseTag = IO_REPARSE_TAG_SYMLINK;
        out->DeviceType = FILE_DEVICE_DISK_FILE_SYSTEM;
        out->DeviceCharacteristics = (v->Writable ? 0 : FILE_READ_ONLY_DEVICE) |
                                     (v->Target->Characteristics & FILE_REMOVABLE_MEDIA);
        out->VolumeSerialNumber.QuadPart = v->Fs.serial;
        StoreId128(&out->FileId128, fileId);
        break;
    }
#endif
    case FileCaseSensitiveInformation: {
        F2_FIXED(FILE_CASE_SENSITIVE_INFORMATION, out);
        out->Flags = standard.Directory && !node->casefold ? FILE_CS_FLAG_CASE_SENSITIVE_DIR : 0;
        break;
    }
    case FileIdInformation: {
        F2_FIXED(FILE_ID_INFORMATION, out);
        out->VolumeSerialNumber = v->Fs.serial;
        StoreId128(&out->FileId, fileId);
        break;
    }
    case FileStreamInformation: {
        if (node->kind != F2_FILE || ccb->Volume)
            break;
        F2_TAIL(FILE_STREAM_INFORMATION, out, StreamName);
        out->StreamNameLength = dataStream.Length;
        out->StreamSize = standard.EndOfFile;
        out->StreamAllocationSize = standard.AllocationSize;
        return CopyName(out, header, size, dataStream.Buffer, dataStream.Length, written);
    }
    case FileCompressionInformation: {
        F2_FIXED(FILE_COMPRESSION_INFORMATION, out);
        out->CompressedFileSize = standard.EndOfFile;
        out->CompressionFormat = COMPRESSION_FORMAT_NONE;
        break;
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
F2QueryVolume(F2_VCB *v, FS_INFORMATION_CLASS type, PVOID buffer, ULONG size, PULONG_PTR written)
{
    static const UNICODE_STRING fileSystemName = RTL_CONSTANT_STRING(L"F2FS");
    ULONG sector = v->Sectors.LogicalBytesPerSector;
    ULONG sectorsPerUnit = v->Fs.block_size / sector;
    /* The segment area starts after the superblock copies and alignment
     * padding. Keep the physical byte count for raw volume information. */
    ULONGLONG units = v->Fs.bytes / v->Fs.block_size - v->Fs.cp;
    ULONGLONG available = v->Writer ? f2_free_blocks(v->Writer) : v->Fs.free_blocks;

    *written = 0;
    if (buffer == NULL || size == 0)
        return STATUS_INFO_LENGTH_MISMATCH;
    switch (type) {
    case FileFsVolumeInformation: {
        ULONG chars = 0;
        F2_TAIL(FILE_FS_VOLUME_INFORMATION, out, VolumeLabel);
        while (chars < RTL_NUMBER_OF(v->Fs.label) && v->Fs.label[chars] != 0)
            ++chars;
        out->VolumeCreationTime = FileTime(v->Fs.root.birth);
        out->VolumeSerialNumber = v->Fs.serial;
        out->VolumeLabelLength = chars * sizeof(WCHAR);
        return CopyName(out, header, size, (PCWCH)v->Fs.label, out->VolumeLabelLength, written);
    }
    case FileFsSizeInformation: {
        F2_FIXED(FILE_FS_SIZE_INFORMATION, out);
        out->TotalAllocationUnits.QuadPart = (LONGLONG)units;
        out->AvailableAllocationUnits.QuadPart = (LONGLONG)available;
        out->SectorsPerAllocationUnit = sectorsPerUnit;
        out->BytesPerSector = sector;
        break;
    }
    case FileFsFullSizeInformation: {
        F2_FIXED(FILE_FS_FULL_SIZE_INFORMATION, out);
        out->TotalAllocationUnits.QuadPart = (LONGLONG)units;
        out->CallerAvailableAllocationUnits.QuadPart = (LONGLONG)available;
        out->ActualAvailableAllocationUnits.QuadPart = (LONGLONG)available;
        out->SectorsPerAllocationUnit = sectorsPerUnit;
        out->BytesPerSector = sector;
        break;
    }
    case FileFsFullSizeInformationEx: {
        F2_FIXED(FILE_FS_FULL_SIZE_INFORMATION_EX, out);
        out->ActualTotalAllocationUnits = units;
        out->CallerTotalAllocationUnits = units;
        out->ActualAvailableAllocationUnits = available;
        out->CallerAvailableAllocationUnits = available;
        out->UsedAllocationUnits = units - available;
        out->AvailableCommittedAllocationUnits = available;
        out->SectorsPerAllocationUnit = sectorsPerUnit;
        out->BytesPerSector = sector;
        break;
    }
    case FileFsAttributeInformation: {
        F2_TAIL(FILE_FS_ATTRIBUTE_INFORMATION, out, FileSystemName);
        out->FileSystemAttributes = FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
                                    FILE_UNICODE_ON_DISK | (v->Writable ? 0 : FILE_READ_ONLY_VOLUME) |
                                    FILE_SUPPORTS_HARD_LINKS | FILE_SUPPORTS_REPARSE_POINTS |
                                    (v->Writable ? 0 : FILE_SUPPORTS_EXTENDED_ATTRIBUTES) |
                                    FILE_SUPPORTS_OPEN_BY_FILE_ID | FILE_SUPPORTS_SPARSE_FILES;
        out->MaximumComponentNameLength = F2_NAME_MAX;
        out->FileSystemNameLength = fileSystemName.Length;
        return CopyName(out, header, size, fileSystemName.Buffer, fileSystemName.Length, written);
    }
    case FileFsDeviceInformation: {
        F2_FIXED(FILE_FS_DEVICE_INFORMATION, out);
        out->DeviceType = FILE_DEVICE_DISK;
        out->Characteristics = (v->Writable ? 0 : FILE_READ_ONLY_DEVICE) |
                               (v->Target->Characteristics & FILE_REMOVABLE_MEDIA);
        break;
    }
    case FileFsSectorSizeInformation: {
        F2_FIXED(FILE_FS_SECTOR_SIZE_INFORMATION, out);
        *out = v->Sectors;
        break;
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
    return STATUS_SUCCESS;
}

#undef F2_TAIL
#undef F2_FIXED

typedef struct _F2_DIR_FORMAT {
    FILE_INFORMATION_CLASS Type;
    ULONG NameOffset;
    ULONG Id64Offset;   /* 0 when there is no corresponding field */
    ULONG Id128Offset;
} F2_DIR_FORMAT;

#define F2_FORMAT(t, s)         {t, FIELD_OFFSET(s, FileName), 0, 0}
#define F2_FORMAT_ID64(t, s)    {t, FIELD_OFFSET(s, FileName), FIELD_OFFSET(s, FileId), 0}
#define F2_FORMAT_ID128(t, s)   {t, FIELD_OFFSET(s, FileName), 0, FIELD_OFFSET(s, FileId)}
#define F2_FORMAT_BOTH(t, s)    {t, FIELD_OFFSET(s, FileName), FIELD_OFFSET(s, FileId), FIELD_OFFSET(s, FileId128)}
static const F2_DIR_FORMAT DirectoryFormats[] = {
    F2_FORMAT(FileNamesInformation, FILE_NAMES_INFORMATION),
    F2_FORMAT(FileDirectoryInformation, FILE_DIRECTORY_INFORMATION),
    F2_FORMAT(FileFullDirectoryInformation, FILE_FULL_DIR_INFORMATION),
    F2_FORMAT(FileBothDirectoryInformation, FILE_BOTH_DIR_INFORMATION),
    F2_FORMAT_ID64(FileIdFullDirectoryInformation, FILE_ID_FULL_DIR_INFORMATION),
    F2_FORMAT_ID64(FileIdBothDirectoryInformation, FILE_ID_BOTH_DIR_INFORMATION),
    F2_FORMAT_ID128(FileIdExtdDirectoryInformation, FILE_ID_EXTD_DIR_INFORMATION),
    F2_FORMAT_ID128(FileIdExtdBothDirectoryInformation, FILE_ID_EXTD_BOTH_DIR_INFORMATION),
    F2_FORMAT_ID64(FileId64ExtdDirectoryInformation, FILE_ID_64_EXTD_DIR_INFORMATION),
    F2_FORMAT_ID64(FileId64ExtdBothDirectoryInformation, FILE_ID_64_EXTD_BOTH_DIR_INFORMATION),
    F2_FORMAT_BOTH(FileIdAllExtdDirectoryInformation, FILE_ID_ALL_EXTD_DIR_INFORMATION),
    F2_FORMAT_BOTH(FileIdAllExtdBothDirectoryInformation, FILE_ID_ALL_EXTD_BOTH_DIR_INFORMATION)
};
#undef F2_FORMAT
#undef F2_FORMAT_ID64
#undef F2_FORMAT_ID128
#undef F2_FORMAT_BOTH

static void
DirectoryHeader(const F2_VCB *v, const F2_DIR_FORMAT *format, PUCHAR target, const F2_NODE *node, ULONG index,
                ULONG nameBytes, BOOLEAN linkDirectory, ULONG eaSize)
{
    RtlZeroMemory(target, format->NameOffset);
    if (format->Type == FileNamesInformation) {
        PFILE_NAMES_INFORMATION row = (PFILE_NAMES_INFORMATION)target;
        row->FileIndex = index;
        row->FileNameLength = nameBytes;
    } else {
        /* All the other formats share the FILE_DIRECTORY_INFORMATION prefix. */
        PFILE_DIRECTORY_INFORMATION row = (PFILE_DIRECTORY_INFORMATION)target;
        FILE_BASIC_INFORMATION basic = {0};
        BasicInfo(v, &basic, node);
        row->FileIndex = index;
        row->CreationTime = basic.CreationTime;
        row->LastAccessTime = basic.LastAccessTime;
        row->LastWriteTime = basic.LastWriteTime;
        row->ChangeTime = basic.ChangeTime;
        row->EndOfFile.QuadPart = FileSize(node);
        row->AllocationSize.QuadPart = AllocationSize(node, v->Fs.block_size);
        row->FileAttributes = basic.FileAttributes;
        if (linkDirectory) row->FileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
        if (format->Type != FileDirectoryInformation)
            ((PFILE_FULL_DIR_INFORMATION)target)->EaSize = eaSize;
        if (node->kind == F2_SYMLINK && format->Type != FileDirectoryInformation) {
            /* Older FULL and BOTH records use EaSize for the reparse tag.
             * All six extended layouts have a dedicated field. */
            if (format->Type == FileFullDirectoryInformation || format->Type == FileBothDirectoryInformation ||
                format->Type == FileIdFullDirectoryInformation || format->Type == FileIdBothDirectoryInformation)
                ((PFILE_FULL_DIR_INFORMATION)target)->EaSize = IO_REPARSE_TAG_SYMLINK;
            else
                ((PFILE_ID_EXTD_DIR_INFORMATION)target)->ReparsePointTag = IO_REPARSE_TAG_SYMLINK;
        }
        row->FileNameLength = nameBytes;
        if (format->Id64Offset != 0) {
            LARGE_INTEGER id;
            id.QuadPart = node->ino;
            RtlCopyMemory(target + format->Id64Offset, &id, sizeof(id));
        }
        if (format->Id128Offset != 0)
            StoreId128(target + format->Id128Offset, node->ino);
    }
}

static NTSTATUS
CapturePattern(PCUNICODE_STRING source, UNICODE_STRING *out)
{
    UNICODE_STRING copy;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(out, sizeof(*out));
    if (source == NULL)
        return STATUS_SUCCESS;

    /* I/O Manager captures this structured input in the IRP, as consumed by
     * FastFAT. Take a private copy for the CCB, including filter-built IRPs. */
    __try {
        copy = *source;
        if ((copy.Length & 1) != 0 || copy.Length > copy.MaximumLength ||
            copy.Length > F2_NAME_MAX * sizeof(WCHAR)) {
            status = STATUS_INVALID_PARAMETER;
        } else if (copy.Length != 0) {
            if (copy.Buffer == NULL) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                out->Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, copy.Length, F2_TAG);
                if (out->Buffer == NULL) {
                    status = STATUS_INSUFFICIENT_RESOURCES;
                } else {
                    RtlCopyMemory(out->Buffer, copy.Buffer, copy.Length);
                    out->Length = copy.Length;
                    out->MaximumLength = copy.Length;
                }
            }
        }
    } __except ((GetExceptionCode() == STATUS_ACCESS_VIOLATION ||
                  GetExceptionCode() == STATUS_DATATYPE_MISALIGNMENT ||
                  GetExceptionCode() == STATUS_IN_PAGE_ERROR ||
                  GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION) ?
                 EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        status = GetExceptionCode();
    }

    if (!NT_SUCCESS(status) && out->Buffer != NULL) {
        ExFreePoolWithTag(out->Buffer, F2_TAG);
        RtlZeroMemory(out, sizeof(*out));
    }
    return status;
}

/* Windows wildcard syntax includes DOS_STAR, DOS_QM and DOS_DOT. Folding
 * a whole expression could change the number of characters matched by ?. */
static BOOLEAN LiteralPattern(PCUNICODE_STRING pattern)
{
    for (ULONG i = 0; i < pattern->Length / sizeof(WCHAR); ++i) {
        switch (pattern->Buffer[i]) {
        case L'*': case L'?': case L'<': case L'>': case L'"':
            return FALSE;
        }
    }
    return pattern->Length != 0;
}

static NTSTATUS
MatchName(UNICODE_STRING *pattern, UNICODE_STRING *name, BOOLEAN ignoreCase,
          const F2_NAME_KEY *key, BOOLEAN *matches)
{
    *matches = TRUE;
    if (pattern->Length == 0)
        return STATUS_SUCCESS;
    if (key) {
        *matches = RtlEqualUnicodeString(pattern, name, FALSE) || F2MatchesKey(key, name);
        return STATUS_SUCCESS;
    }

    /* FsRtl may allocate temporary matching state and raise on allocation failure. */
    __try {
        *matches = FsRtlIsNameInUnUpcasedExpression(pattern, name, ignoreCase, NULL);
    } __except (GetExceptionCode() == STATUS_INSUFFICIENT_RESOURCES ?
                 EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

/* The volume gate protects these pages. A cache hit requires both a name
 * resolution and a matching full inode number. Verification drops all pages
 * before checking the media. */
#define INODES_PER_PAGE 512u
#define MAX_UNUSED_BATCHES 16u
#define FILTER_WARMUP 8u
typedef struct _F2_INODE_ROW {
    F2_NODE Node;
    F2_DIRECT Direct;
    ULONG EaSize, InlinePage;
    USHORT InlineOffset;
    BOOLEAN EaValid, Prefetched, EmptyEa, HasDirect;
} INODE_ROW;
C_ASSERT(sizeof(INODE_ROW) * INODES_PER_PAGE <= 65536u);
C_ASSERT(INODES_PER_PAGE % F2_INODE_GROUP == 0);
C_ASSERT(F2_INLINE_PAGE_BYTES <= MAXUSHORT + 1u);

VOID F2DropInodes(F2_VCB *v)
{
    for (ULONG i = 0; i < RTL_NUMBER_OF(v->InlinePages); ++i) {
        if (v->InlinePages[i]) {
            ExFreePoolWithTag(v->InlinePages[i], F2_TAG);
            v->InlinePages[i] = NULL;
        }
    }
    v->InlinePage = v->InlineUsed = 0;
    for (ULONG i = 0; i < RTL_NUMBER_OF(v->Inodes); ++i) {
        if (v->Inodes[i]) {
            ExFreePoolWithTag(v->Inodes[i], F2_TAG);
            v->Inodes[i] = NULL;
        }
    }
}

static INODE_ROW *InodeRow(F2_VCB *v, ULONG ino, BOOLEAN allocate)
{
    ULONG bucket = ino / INODES_PER_PAGE % F2_INODE_BUCKETS;
    INODE_ROW *page = v->Inodes[bucket];
    if (!page && allocate) {
        page = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*page) * INODES_PER_PAGE, F2_TAG);
        v->Inodes[bucket] = page;
    }
    return page ? &page[ino % INODES_PER_PAGE] : NULL;
}

static VOID RememberInode(INODE_ROW *row, const F2_NODE *node)
{
    if (row && row->Node.ino != node->ino) {
        row->Node = *node;
        row->EaValid = FALSE;
        row->EmptyEa = FALSE;
        row->HasDirect = FALSE;
        row->InlinePage = 0;
        row->Prefetched = FALSE;
    }
}

typedef struct {
    F2_VCB *Volume;
    ULONG Requested;
} INODE_BATCH;

/* Pack complete payloads into a per-volume ring. Page numbers start at
 * one and never wrap. Recycling a slot invalidates every reference to
 * the old page without visiting the inode table. Gate serializes copies. */
static void StoreInline(F2_VCB *v, INODE_ROW *row, const uint8_t *bytes)
{
    if (!row->Node.size || row->Node.size > F2_MAX_BLOCK) return;
    ULONG length = (ULONG)row->Node.size;
    ULONG page = v->InlinePage;
    if (!page || length > F2_INLINE_PAGE_BYTES - v->InlineUsed) {
        if (page == MAXULONG) return;
        PUCHAR *slot = &v->InlinePages[page % F2_INLINE_PAGES];
        if (!*slot) {
            *slot = ExAllocatePool2(POOL_FLAG_PAGED, F2_INLINE_PAGE_BYTES, F2_TAG);
            if (!*slot) return;
        }
        v->InlinePage = ++page;
        v->InlineUsed = 0;
    }
    PUCHAR data = v->InlinePages[(page - 1) % F2_INLINE_PAGES];
    RtlCopyMemory(data + v->InlineUsed, bytes, length);
    row->InlineOffset = (USHORT)v->InlineUsed;
    row->InlinePage = page;
    v->InlineUsed += length;
}

/* Only a listing that actually checked the entire empty area can skip
 * xattr I/O. A zero Windows EA size alone is not sufficient. */
BOOLEAN F2EmptyEa(F2_VCB *v, const F2_NODE *node)
{
    INODE_ROW *row = InodeRow(v, node->ino, FALSE);
    return row && row->EmptyEa && !node->xattr_nid &&
           RtlEqualMemory(&row->Node, node, sizeof(*node));
}

BOOLEAN F2TryInlineRead(F2_VCB *v, const F2_NODE *node, uint64_t offset, PUCHAR out,
                        uint32_t length, uint32_t *done, ULONG irpFlags, ULONG fileFlags)
{
    if (!node->inline_data || node->kind != F2_FILE || node->unsupported || node->verity ||
        node->compression || node->cluster_pages || !length || offset >= node->size ||
        FlagOn(irpFlags, IRP_NOCACHE | IRP_PAGING_IO) || FlagOn(fileFlags, FO_NO_INTERMEDIATE_BUFFERING))
        return FALSE;
    INODE_ROW *row = InodeRow(v, node->ino, FALSE);
    if (!row || !row->InlinePage || v->InlinePage - row->InlinePage >= F2_INLINE_PAGES ||
        !RtlEqualMemory(&row->Node, node, sizeof(*node)) ||
        node->size > F2_INLINE_PAGE_BYTES - row->InlineOffset)
        return FALSE;
    PUCHAR data = v->InlinePages[(row->InlinePage - 1) % F2_INLINE_PAGES];
    uint32_t count = (uint32_t)min(node->size - offset, length);
    RtlCopyMemory(out, data + row->InlineOffset + (ULONG)offset, count);
    *done = count;
    return TRUE;
}

/* The caller holds Gate until the synchronous read completes. Never give
 * a private reader a pointer into a paged directory cache. */
const F2_DIRECT *F2ListedBlocks(F2_VCB *v, const F2_NODE *node, ULONG irpFlags, ULONG fileFlags)
{
    if (node->inline_data || node->kind != F2_FILE || node->unsupported || node->verity ||
        node->compression || node->cluster_pages || v->Fs.recovery.count || v->Fs.recovery.orphan_count ||
        FlagOn(irpFlags, IRP_NOCACHE | IRP_PAGING_IO) || FlagOn(fileFlags, FO_NO_INTERMEDIATE_BUFFERING))
        return NULL;
    INODE_ROW *row = InodeRow(v, node->ino, FALSE);
    if (!row || !row->HasDirect || !RtlEqualMemory(&row->Node, node, sizeof(*node))) return NULL;
    return &row->Direct;
}

static void StoreInode(void *context, const F2_NODE *node, int emptyEa, const uint8_t *bytes,
                       const F2_DIRECT *direct)
{
    INODE_BATCH *batch = context;
    INODE_ROW *row = InodeRow(batch->Volume, node->ino, FALSE);
    /* All neighbors are in the same allocated page. Never evict an
     * existing entry to speculate about an unrelated file. */
    if (!row || (row->Node.ino && node->ino != batch->Requested)) return;
    RememberInode(row, node);
    row->Prefetched = node->ino != batch->Requested;
    if (bytes) StoreInline(batch->Volume, row, bytes);
    if (direct) {
        row->Direct = *direct;
        row->HasDirect = TRUE;
    }
    if (emptyEa) {
        row->EmptyEa = TRUE;
        row->EaSize = 0;
        row->EaValid = TRUE;
    }
}

int F2ChildInode(F2_VCB *v, ULONG ino, F2_NODE *node)
{
    INODE_ROW *row = InodeRow(v, ino, FALSE);
    if (row && ino && row->Node.ino == ino) {
        *node = row->Node;
        return F2_OK;
    }
    return f2_inode(&v->Fs, ino, node);
}

static NTSTATUS DirectoryInode(F2_VCB *v, F2_CCB *ccb, ULONG ino, BOOLEAN needEa,
                               BOOLEAN batch, F2_NODE *node, PULONG eaSize)
{
    const F2_NODE *parent = &ccb->Fcb->Node;
    BOOLEAN large = !parent->inline_data && parent->size > 2u * v->Fs.block_size;
    INODE_ROW *row = InodeRow(v, ino, large);
    INODE_BATCH context = {v, ino};
    if (batch && large && row && ino && row->Node.ino != ino &&
        ccb->UnusedBatches < MAX_UNUSED_BATCHES && v->Fs.read_blocks) {
        int code = f2_inode_batch(&v->Fs, ino, v->Io.Bounce, v->Io.BounceBlocks, StoreInode, &context);
        if (code == F2_OK) {
            ++ccb->UnusedBatches;
        } else if (code == F2_BATCH_IO) {
            /* A neighboring sector may be unreadable. Retry just the demand
             * page below, without swallowing a media change. */
            if (v->Io.Status == STATUS_VERIFY_REQUIRED || v->Io.Status == STATUS_MEDIA_CHANGED)
                return v->Io.Status;
            ccb->UnusedBatches = MAX_UNUSED_BATCHES;
        } else if (code != F2_END) {
            return F2Status(v, code);
        }
    }
    if (row && ino && row->Node.ino == ino) {
        if (row->Prefetched && ccb->UnusedBatches) --ccb->UnusedBatches;
        row->Prefetched = FALSE;
        *node = row->Node;
    } else {
        /* The first query may request only one entry. Keep its validated
         * payload before an EA query reuses the scratch. Only speculative
         * reads of neighboring inodes depend on batch eligibility. */
        int code = large && row && ino ?
            f2_list_inode(&v->Fs, ino, node, StoreInode, &context) : f2_inode(&v->Fs, ino, node);
        if (code != F2_OK) return F2Status(v, code);
        RememberInode(row, node);
    }
    if (!needEa) return STATUS_SUCCESS;
    if (row && row->EaValid) {
        *eaSize = row->EaSize;
        return STATUS_SUCCESS;
    }
    NTSTATUS status = F2EaSize(v, node, eaSize);
    /* Never cache the fallback for a malformed optional attribute stream.
     * Explicit EA queries must still report corruption. */
    if (status == STATUS_FILE_CORRUPT_ERROR) return STATUS_SUCCESS;
    if (NT_SUCCESS(status) && row) {
        row->EaSize = *eaSize;
        row->EaValid = TRUE;
    }
    return status;
}

NTSTATUS
F2QueryDirectory(F2_VCB *v, F2_CCB *ccb, PIO_STACK_LOCATION stack,
                 PVOID buffer, ULONG size, PULONG_PTR written)
{
    const F2_DIR_FORMAT *format = NULL;
    ULONG_PTR current = 0, previous = 0;
    F2_ENTRY entry = {0};
    F2_NODE node;
    WCHAR nameBuffer[F2_NAME_MAX];
    UNICODE_STRING name, temporary = {0};
    UNICODE_STRING *pattern;
    BOOLEAN noUpdate, initial, ignoreCase;
    uint64_t cursor;
    ULONG_PTR alignmentMask;
    NTSTATUS status;

    *written = 0;
    if (stack == NULL || stack->FileObject == NULL || ccb == NULL)
        return STATUS_INVALID_PARAMETER;
    if (ccb->Volume || ccb->Fcb == NULL || ccb->Fcb->Node.kind != F2_DIR)
        return STATUS_NOT_A_DIRECTORY;

    for (ULONG i = 0; i < RTL_NUMBER_OF(DirectoryFormats); ++i)
        if (DirectoryFormats[i].Type == stack->Parameters.QueryDirectory.FileInformationClass) {
            format = &DirectoryFormats[i];
            break;
        }
    if (format == NULL)
        return STATUS_INVALID_INFO_CLASS;
    if (buffer == NULL || size < format->NameOffset)
        return STATUS_BUFFER_TOO_SMALL;
    alignmentMask = format->Type == FileNamesInformation ? 3 : 7;
    if (((ULONG_PTR)buffer & alignmentMask) != 0)
        return STATUS_DATATYPE_MISALIGNMENT;
    if (ccb->Fcb->Node.unsupported)
        return STATUS_NOT_SUPPORTED;

    pattern = &ccb->Pattern;
    noUpdate = BooleanFlagOn(stack->Flags, SL_NO_CURSOR_UPDATE);
    initial = ccb->FirstQuery;
    ignoreCase = !BooleanFlagOn(stack->FileObject->Flags, FO_OPENED_CASE_SENSITIVE);
    if (noUpdate && stack->Parameters.QueryDirectory.FileName != NULL) {
        status = CapturePattern(stack->Parameters.QueryDirectory.FileName, &temporary);
        if (!NT_SUCCESS(status))
            return status;
        pattern = &temporary;
    } else if (initial && !noUpdate) {
        status = CapturePattern(stack->Parameters.QueryDirectory.FileName, &ccb->Pattern);
        if (!NT_SUCCESS(status))
            return status;
        ccb->FirstQuery = FALSE;
    }
    cursor = (noUpdate || initial || BooleanFlagOn(stack->Flags, SL_RESTART_SCAN)) ? 0 : ccb->Cursor;
    if (BooleanFlagOn(stack->Flags, SL_INDEX_SPECIFIED))
        cursor = stack->Parameters.QueryDirectory.FileIndex;

    /* An absolute open after enumeration will resolve the parent again. */
    const F2_NODE *parent = &ccb->Fcb->Node;
    /* The parser skips the "." and ".." of every directory. Programs expect
     * them everywhere but in the root, and take a listing without any entry
     * for a missing directory. Cursors 0 and 1 stand for these two. */
    const uint64_t dots = parent->ino == v->Fs.root.ino ? 0 : 2;
    if (!cursor && !parent->inline_data && parent->size > 2u * v->Fs.block_size)
        RememberInode(InodeRow(v, parent->ino, TRUE), parent);

    F2_NAME_KEY key;
    BOOLEAN fold = ccb->Fcb->Node.casefold && ignoreCase && LiteralPattern(pattern);
    if (fold) {
        status = F2NameKey(v, pattern, &key);
        if (!NT_SUCCESS(status)) {
            if (temporary.Buffer) ExFreePoolWithTag(temporary.Buffer, F2_TAG);
            return status;
        }
    }

    BOOLEAN batch = !BooleanFlagOn(stack->Flags, SL_RETURN_SINGLE_ENTRY | SL_INDEX_SPECIFIED) &&
        !noUpdate && size >= F2_BLOCK && format->Type != FileNamesInformation;
    BOOLEAN filtered = pattern->Length && !(pattern->Length == sizeof(WCHAR) && pattern->Buffer[0] == L'*');
    /* Only speculate after a wildcard has produced a run of actual
     * results. Count entries committed to this handle's cursor, never
     * short-buffer retries. A miss ends the run immediately. */
    UCHAR streak = batch && cursor ? ccb->ConsecutiveMatches : 0;
    if (filtered && LiteralPattern(pattern)) batch = FALSE;
    name.Buffer = nameBuffer;
    name.MaximumLength = sizeof(nameBuffer);
    for (;;) {
        const BOOLEAN dot = cursor < dots;
        uint64_t candidate = dot ? cursor + 1 : cursor - dots;
        int code = F2_OK;
        if (!dot) {
            code = f2_next(&v->Fs, parent, &candidate, &entry);
            candidate += dots;
        }
        BOOLEAN linkDirectory = FALSE;
        BOOLEAN matches;
        ULONG_PTR recordBytes;

        if (code == F2_END) {
            F2IndexName(v, parent, cursor - dots, cursor - dots, NULL, NULL);
            F2IndexParent(v, ccb);
            status = *written != 0 ? STATUS_SUCCESS : initial ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
            break;
        }
        if (code != F2_OK || candidate <= cursor) {
            status = *written != 0 ? STATUS_SUCCESS : F2Status(v, code == F2_OK ? F2_BAD : code);
            break;
        }

        if (dot) {
            nameBuffer[0] = nameBuffer[1] = L'.';
            name.Length = (USHORT)(candidate * sizeof(WCHAR));
        } else if (!NT_SUCCESS(F2DecodeName(&entry, &name))) {
            streak = 0;
            F2IndexName(v, parent, cursor - dots, candidate - dots, &entry, NULL);
            cursor = candidate;
            continue;
        } else {
            F2IndexName(v, parent, cursor - dots, candidate - dots, &entry, &name);
        }
        status = MatchName(pattern, &name, ignoreCase, fold ? &key : NULL, &matches);
        if (!NT_SUCCESS(status)) {
            if (*written != 0)
                status = STATUS_SUCCESS;
            break;
        }
        if (!matches) {
            streak = 0;
            cursor = candidate;
            continue;
        }

        if ((ULONG_PTR)format->NameOffset + name.Length > size - current &&
            (*written != 0 || !initial)) {
            status = STATUS_SUCCESS;
            break;
        }

        ULONG eaSize = 0;
        if (dot) {
            /* The parent is unknown after an open by ID. Report zero then. */
            node = *parent;
            if (candidate == dots) node.ino = ccb->ParentIno;
        } else if (format->Type != FileNamesInformation) {
            BOOLEAN prefetch = batch && (!filtered || streak == FILTER_WARMUP);
            status = DirectoryInode(v, ccb, entry.ino,
                                    format->Type != FileDirectoryInformation, prefetch, &node, &eaSize);
            if (status == STATUS_FILE_CORRUPT_ERROR) {
                /* The name is still valid. Report it without metadata so that
                 * one damaged inode cannot hide the entries after it. Opening
                 * it still fails. An I/O error keeps the cursor for a retry. */
                RtlZeroMemory(&node, sizeof(node));
                node.ino = entry.ino;
                node.kind = entry.type == F2_DENTRY_DIRECTORY ? F2_DIR : F2_FILE;
                eaSize = 0;
                status = STATUS_SUCCESS;
            }
            if (!NT_SUCCESS(status)) {
                if (*written != 0) status = STATUS_SUCCESS;
                break;
            }
            if (node.kind == F2_SYMLINK && !node.unsupported) {
                status = F2LinkDirectory(v, ccb, &node, &linkDirectory);
                if (!NT_SUCCESS(status)) {
                    if (*written != 0) status = STATUS_SUCCESS;
                    break;
                }
            }
        } else {
            RtlZeroMemory(&node, sizeof(node));
        }

        if (*written != 0) {
            RtlZeroMemory((PUCHAR)buffer + *written, current - *written);
            *(PULONG)((PUCHAR)buffer + previous) = (ULONG)(current - previous);
        }
        DirectoryHeader(v, format, (PUCHAR)buffer + current, &node,
                         candidate <= MAXULONG ? (ULONG)candidate : 0, name.Length, linkDirectory, eaSize);
        status = CopyName((PUCHAR)buffer + current, format->NameOffset, size - (ULONG)current,
                          name.Buffer, name.Length, &recordBytes);
        *written = current + recordBytes;
        if (status == STATUS_BUFFER_OVERFLOW)
            break; /* retry from the same entry with a larger buffer */

        cursor = candidate;
        if (!dot && batch && filtered && streak < FILTER_WARMUP) ++streak;
        if (BooleanFlagOn(stack->Flags, SL_RETURN_SINGLE_ENTRY))
            break;
        previous = current;
        current = (*written + alignmentMask) & ~alignmentMask;
        if (current > size || format->NameOffset > size - current)
            break;
    }

    if (!noUpdate) {
        ccb->Cursor = cursor;
        ccb->ConsecutiveMatches = streak;
    }
    if (temporary.Buffer != NULL)
        ExFreePoolWithTag(temporary.Buffer, F2_TAG);
    return status;
}
