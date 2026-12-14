/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define Check(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

DECLSPEC_IMPORT BOOLEAN NTAPI RtlIsNameInUnUpcasedExpression(PUNICODE_STRING, PUNICODE_STRING, BOOLEAN, PWCH);
static SIZE_T allocations;

static PVOID NTAPI Alloc(POOL_FLAGS flags, SIZE_T size, ULONG tag)
{
    UNREFERENCED_PARAMETER(flags);
    Check(tag == F2_TAG);
    ++allocations;
    return calloc(1, size);
}

static VOID NTAPI Free(PVOID p, ULONG tag)
{
    Check(p != NULL && tag == F2_TAG && allocations != 0);
    --allocations;
    free(p);
}

static BOOLEAN NTAPI Match(PUNICODE_STRING p, PUNICODE_STRING n, BOOLEAN ignore, PWCH table)
{
    return RtlIsNameInUnUpcasedExpression(p, n, ignore, table);
}

PVOID (NTAPI *__imp_ExAllocatePool2)(POOL_FLAGS, SIZE_T, ULONG) = Alloc;
VOID (NTAPI *__imp_ExFreePoolWithTag)(PVOID, ULONG) = Free;
BOOLEAN (NTAPI *__imp_FsRtlIsNameInUnUpcasedExpression)(PUNICODE_STRING, PUNICODE_STRING, BOOLEAN, PWCH) = Match;

static const char *rows[] = {"a.txt", "bad:ads", "\xED\x95\x9C\xEA\xB8\x80.txt",
                             "e\xF0\x9F\x99\x82.txt", "last.bin"};

int f2_next(F2_VOLUME *v, const F2_NODE *dir, uint64_t *cursor, F2_ENTRY *out)
{
    UNREFERENCED_PARAMETER(v);
    Check(dir->kind == F2_DIR);
    if (*cursor >= RTL_NUMBER_OF(rows))
        return F2_END;
    out->ino = 10 + (ULONG)*cursor;
    out->length = (USHORT)strlen(rows[*cursor]);
    memcpy(out->name, rows[*cursor], out->length);
    out->name[out->length] = 0;
    ++*cursor;
    return F2_OK;
}

int f2_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out)
{
    UNREFERENCED_PARAMETER(v);
    memset(out, 0, sizeof(*out));
    out->ino = ino;
    out->kind = F2_FILE;
    out->size = (uint64_t)ino * 111;
    out->links = 1;
    return F2_OK;
}

NTSTATUS F2Status(F2_VCB *v, int code)
{
    UNREFERENCED_PARAMETER(v);
    Check(code != F2_OK);
    return STATUS_FILE_CORRUPT_ERROR;
}

static F2_VCB volume;
static F2_FCB fcb;
static F2_CCB ccb;
static DEVICE_OBJECT disk;
static FILE_OBJECT file;
static IO_STACK_LOCATION irp;
static DECLSPEC_ALIGN(8) unsigned char output[4096];
static ULONG_PTR written;

static void Handle(void)
{
    if (ccb.Pattern.Buffer != NULL)
        Free(ccb.Pattern.Buffer, F2_TAG);
    memset(&ccb, 0, sizeof(ccb));
    ccb.Fcb = &fcb;
    ccb.FirstQuery = TRUE;
    ccb.Access = FILE_READ_DATA | FILE_READ_ATTRIBUTES;
}

static NTSTATUS RunQ(FILE_INFORMATION_CLASS type, UCHAR flags, ULONG size, UNICODE_STRING *pattern)
{
    irp.FileObject = &file;
    irp.Flags = flags;
    irp.Parameters.QueryDirectory.FileInformationClass = type;
    irp.Parameters.QueryDirectory.FileName = pattern;
    memset(output, 0xAA, sizeof(output));
    NTSTATUS result = F2QueryDirectory(&volume, &ccb, &irp, output, size, &written);
    Check(written <= size);
    for (ULONG i = size; i < sizeof(output); ++i)
        Check(output[i] == 0xAA);
    return result;
}

static void CheckName(const WCHAR *text, const WCHAR *actual, ULONG bytes)
{
    UNICODE_STRING expected;
    RtlInitUnicodeString(&expected, text);
    Check(bytes == expected.Length && memcmp(actual, text, bytes) == 0);
}

static void Names(void)
{
    F2_ENTRY entry = {0};
    WCHAR buffer[F2_NAME_MAX];
    UNICODE_STRING s = {0, sizeof(buffer), buffer};
    const char *invalid[] = {".", "..", "con.txt", "COM\xC2\xB9.ext", "PRN .txt", "a:b",
                             "x. ", "x/y", "x\\z", "\xED\xA0\x80", "\xC0\x80", "\xFF"};
    for (ULONG i = 0; i < RTL_NUMBER_OF(invalid); ++i) {
        entry.length = (USHORT)strlen(invalid[i]);
        memcpy(entry.name, invalid[i], entry.length);
        Check(F2DecodeName(&entry, &s) == STATUS_OBJECT_NAME_INVALID && s.Length == 0);
    }
    entry.length = (USHORT)strlen(rows[3]);
    memcpy(entry.name, rows[3], entry.length);
    Check(F2DecodeName(&entry, &s) == STATUS_SUCCESS && s.Length == 7 * sizeof(WCHAR));
    Check(s.Buffer[0] == L'e' && s.Buffer[1] == 0xD83D && s.Buffer[2] == 0xDE42);
}

static void DirectoryFormats(void)
{
#define LAYOUT(type, entry) {type, FIELD_OFFSET(entry, FileName), FIELD_OFFSET(entry, FileNameLength)}
    static const struct { FILE_INFORMATION_CLASS type; ULONG name; ULONG length; } formats[] = {
        LAYOUT(FileNamesInformation, FILE_NAMES_INFORMATION),
        LAYOUT(FileDirectoryInformation, FILE_DIRECTORY_INFORMATION),
        LAYOUT(FileFullDirectoryInformation, FILE_FULL_DIR_INFORMATION),
        LAYOUT(FileBothDirectoryInformation, FILE_BOTH_DIR_INFORMATION),
        LAYOUT(FileIdFullDirectoryInformation, FILE_ID_FULL_DIR_INFORMATION),
        LAYOUT(FileIdBothDirectoryInformation, FILE_ID_BOTH_DIR_INFORMATION),
        LAYOUT(FileIdExtdDirectoryInformation, FILE_ID_EXTD_DIR_INFORMATION),
        LAYOUT(FileIdExtdBothDirectoryInformation, FILE_ID_EXTD_BOTH_DIR_INFORMATION),
        LAYOUT(FileId64ExtdDirectoryInformation, FILE_ID_64_EXTD_DIR_INFORMATION),
        LAYOUT(FileId64ExtdBothDirectoryInformation, FILE_ID_64_EXTD_BOTH_DIR_INFORMATION),
        LAYOUT(FileIdAllExtdDirectoryInformation, FILE_ID_ALL_EXTD_DIR_INFORMATION),
        LAYOUT(FileIdAllExtdBothDirectoryInformation, FILE_ID_ALL_EXTD_BOTH_DIR_INFORMATION)
    };
#undef LAYOUT
    for (size_t i = 0; i < RTL_NUMBER_OF(formats); ++i) {
        Handle();
        ULONG bytes = formats[i].name + 5 * sizeof(WCHAR);
        Check(RunQ(formats[i].type, SL_RETURN_SINGLE_ENTRY, bytes, NULL) == STATUS_SUCCESS);
        Check(written == bytes && *(const ULONG *)output == 0);
        CheckName(L"a.txt", (const WCHAR *)(output + formats[i].name),
                  *(const ULONG *)(output + formats[i].length));
    }
    puts("PASS 12 WDK directory information layouts with exact-sized buffers.");
}

static void Directory(void)
{
    const WCHAR *expected[] = {L"a.txt", L"\uD55C\uAE00.txt", L"e\xD83D\xDE42.txt", L"last.bin"};
    UNICODE_STRING pattern = RTL_CONSTANT_STRING(L"*.TXT");
    UNICODE_STRING alt = RTL_CONSTANT_STRING(L"last.*");
    PFILE_ID_EXTD_BOTH_DIR_INFORMATION row;
    ULONG start = 0;

    Handle();
    Check(RunQ(FileIdExtdBothDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    for (ULONG i = 0; i < RTL_NUMBER_OF(expected); ++i) {
        row = (PFILE_ID_EXTD_BOTH_DIR_INFORMATION)(output + start);
        ULONG ino = 0;
        memcpy(&ino, &row->FileId, sizeof(ino));
        CheckName(expected[i], row->FileName, row->FileNameLength);
        Check(ino == 10 + i + (i != 0) && row->ShortNameLength == 0 &&
              row->EndOfFile.QuadPart == ino * 111 && row->FileAttributes == FILE_ATTRIBUTE_READONLY);
        if (i != RTL_NUMBER_OF(expected) - 1) {
            Check((row->NextEntryOffset & 7) == 0 && row->NextEntryOffset > row->FileNameLength);
            start += row->NextEntryOffset;
        } else {
            Check(row->NextEntryOffset == 0);
            Check(written == start + FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileName) + row->FileNameLength);
        }
    }
    Check(RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_NO_MORE_FILES && written == 0);

    Handle();
    Check(RunQ(FileNamesInformation, 0, 15, &pattern) == STATUS_BUFFER_OVERFLOW &&
          written == 14 && ccb.Cursor == 0);
    PFILE_NAMES_INFORMATION name = (PFILE_NAMES_INFORMATION)output;
    Check(name->FileNameLength == 10 && name->FileName[0] == L'a');
    Check(RunQ(FileNamesInformation, 0, 15, NULL) == STATUS_SUCCESS && written == 0 && ccb.Cursor == 0);
    Check(RunQ(FileNamesInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), &alt) == STATUS_SUCCESS && ccb.Cursor == 1);
    CheckName(L"a.txt", name->FileName, name->FileNameLength);
    Check(RunQ(FileNamesInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS && ccb.Cursor == 3);
    CheckName(L"\uD55C\uAE00.txt", name->FileName, name->FileNameLength);
    Check(RunQ(FileNamesInformation, SL_RESTART_SCAN | SL_RETURN_SINGLE_ENTRY, sizeof(output), &alt) == STATUS_SUCCESS);
    CheckName(L"a.txt", name->FileName, name->FileNameLength);
    Check(RunQ(FileNamesInformation, SL_NO_CURSOR_UPDATE | SL_RETURN_SINGLE_ENTRY, sizeof(output), &alt) == STATUS_SUCCESS &&
          ccb.Cursor == 1);
    CheckName(L"last.bin", name->FileName, name->FileNameLength);
    Check(RunQ(FileNamesInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    CheckName(L"\uD55C\uAE00.txt", name->FileName, name->FileNameLength);

    Handle();
    file.Flags |= FO_OPENED_CASE_SENSITIVE;
    Check(RunQ(FileNamesInformation, 0, sizeof(output), &pattern) == STATUS_NO_SUCH_FILE && !written);
    file.Flags &= ~FO_OPENED_CASE_SENSITIVE;
    Handle();
    Check(RunQ(FileNamesInformation, 0, 11, NULL) == STATUS_BUFFER_TOO_SMALL && !written && ccb.FirstQuery);
    Check(RunQ(FileNameInformation, 0, sizeof(output), NULL) == STATUS_INVALID_INFO_CLASS && !written && ccb.FirstQuery);
    irp.Parameters.QueryDirectory.FileInformationClass = FileNamesInformation;
    irp.Parameters.QueryDirectory.FileName = NULL;
    irp.Flags = SL_RETURN_SINGLE_ENTRY;
    Check(F2QueryDirectory(&volume, &ccb, &irp, output + 4, sizeof(output) - 4, &written) ==
          STATUS_SUCCESS && written == FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName) + 10);
    name = (PFILE_NAMES_INFORMATION)(output + 4);
    CheckName(L"a.txt", name->FileName, name->FileNameLength);

    Handle();
    Check(RunQ(FileNamesInformation, 0, sizeof(output), (PUNICODE_STRING)(ULONG_PTR)1) ==
          STATUS_ACCESS_VIOLATION && written == 0 && ccb.FirstQuery);
    Check(allocations == 0);
}

static void Attributes(void)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\e\xD83D\xDE42.txt");
    FILE_ALL_INFORMATION *all = (FILE_ALL_INFORMATION *)output;
    FILE_FS_ATTRIBUTE_INFORMATION *fs = (FILE_FS_ATTRIBUTE_INFORMATION *)output;
    ULONG limit;

    ccb.Name = path;
    fcb.Node.kind = F2_FILE;
    fcb.Node.size = (uint64_t)5 * 1024 * 1024 * 1024 + 100;
    fcb.Node.ino = 57;
    fcb.Node.links = 2;
    fcb.Node.mtime = 1700000000;
    disk.AlignmentRequirement = 511;
    file.CurrentByteOffset.QuadPart = 99000;
    file.Flags = FO_SYNCHRONOUS_IO;
    volume.Fs.serial = 323432;
    volume.Fs.bytes = 128 * 1024 * 1024;

    Check(F2QueryFile(&volume, &ccb, &file, FileAllInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    CheckName(path.Buffer, all->NameInformation.FileName, all->NameInformation.FileNameLength);
    Check(all->InternalInformation.IndexNumber.QuadPart == 57 &&
          all->BasicInformation.FileAttributes == FILE_ATTRIBUTE_READONLY &&
          all->BasicInformation.LastWriteTime.QuadPart == (11644473600LL + 1700000000LL) * 10000000 &&
          all->StandardInformation.EndOfFile.QuadPart == (LONGLONG)fcb.Node.size &&
          all->StandardInformation.NumberOfLinks == 2 &&
          all->AlignmentInformation.AlignmentRequirement == 511 &&
          all->AccessInformation.AccessFlags == ccb.Access &&
          all->PositionInformation.CurrentByteOffset.QuadPart == 99000 &&
          all->ModeInformation.Mode == FILE_SYNCHRONOUS_IO_NONALERT);
    limit = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName) + 6;
    Check(F2QueryFile(&volume, &ccb, &file, FileAllInformation, output, limit, &written) == STATUS_BUFFER_OVERFLOW);
    Check(written == limit - 2 && all->NameInformation.FileNameLength == path.Length); /* no split surrogate */

    Check(F2QueryFile(&volume, &ccb, &file, FileStatBasicInformation, output, sizeof(output), &written) ==
          STATUS_SUCCESS);
    PFILE_STAT_BASIC_INFORMATION basic = (PFILE_STAT_BASIC_INFORMATION)output;
    ULONG ino;
    memcpy(&ino, &basic->FileId128, sizeof(ino));
    Check(ino == 57 && basic->FileId.QuadPart == 57 && basic->VolumeSerialNumber.QuadPart == 323432);

    Check(F2QueryVolume(&volume, FileFsAttributeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    CheckName(L"F2FS", fs->FileSystemName, fs->FileSystemNameLength);
    Check((fs->FileSystemAttributes & (FILE_READ_ONLY_VOLUME | FILE_CASE_SENSITIVE_SEARCH)) ==
          (FILE_READ_ONLY_VOLUME | FILE_CASE_SENSITIVE_SEARCH));
    Check((fs->FileSystemAttributes & FILE_PERSISTENT_ACLS) == 0);

    disk.SectorSize = 4096;
    Check(F2QueryVolume(&volume, FileFsSizeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    PFILE_FS_SIZE_INFORMATION size = (PFILE_FS_SIZE_INFORMATION)output;
    Check(size->BytesPerSector == 4096 && size->SectorsPerAllocationUnit == 1 &&
          size->AvailableAllocationUnits.QuadPart == 0 && size->TotalAllocationUnits.QuadPart == 32768);
}

int main(void)
{
    volume.Target = &disk;
    fcb.Node.kind = F2_DIR;
    Names();
    DirectoryFormats();
    Directory();
    Attributes();
    puts("PASS  WDK query object and NTDLL string routines. UTF-8, name filtering, directory flags, case, pagination, boundary lengths, SEH and file/volume attributes.");
    return 0;
}
