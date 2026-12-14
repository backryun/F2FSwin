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

enum {
    LINK_ROOT = 3, LINK_SUB, LINK_NESTED, LINK_DATA, LINK_CHILD,
    FOLD_DIR = 60, FOLD_STREET, FOLD_CAFE, FOLD_SUBDIR, FOLD_DATA,
    FOLD_ABSOLUTE_LINK, FOLD_RELATIVE_LINK, PLAIN_STREET, PLAIN_FIRST, PLAIN_SECOND,
    FOLD_EXPANDING_DIR, FOLD_EXPANDING_FILE
};
static BOOLEAN TestLinks;
static const struct {
    ULONG parent;
    ULONG ino;
    ULONG kind;
    const char *name;
    const char *target;
} links[] = {
    {LINK_ROOT, LINK_DATA, F2_FILE, "Data.bin", NULL},
    {LINK_ROOT, LINK_DATA, F2_FILE, "Alias.bin", NULL},
    {LINK_ROOT, LINK_SUB, F2_DIR, "Sub", NULL},
    {LINK_SUB, LINK_DATA, F2_FILE, "Hard.bin", NULL},
    {LINK_SUB, LINK_NESTED, F2_DIR, "Nested", NULL},
    {LINK_NESTED, LINK_CHILD, F2_FILE, "Child", NULL},
    {LINK_ROOT, 20, F2_SYMLINK, "rel", "Data.bin"},
    {LINK_ROOT, 21, F2_SYMLINK, "absolute", "/Data.bin"},
    {LINK_ROOT, 22, F2_SYMLINK, "chain", "Sub/up"},
    {LINK_ROOT, 23, F2_SYMLINK, "directory", "Sub/Nested"},
    {LINK_SUB, 24, F2_SYMLINK, "up", "../Data.bin"},
    {LINK_ROOT, 25, F2_SYMLINK, "loop1", "loop2"},
    {LINK_ROOT, 26, F2_SYMLINK, "loop2", "loop1"},
    {LINK_ROOT, 27, F2_SYMLINK, "escape", "../Data.bin"},
    {LINK_ROOT, 28, F2_SYMLINK, "winpath", "C:\\outside"},
    {LINK_ROOT, 29, F2_SYMLINK, "wrongcase", "DATA.BIN"},
    {LINK_ROOT, 30, F2_SYMLINK, "badutf8", "\xff"},
    {LINK_ROOT, 31, F2_SYMLINK, "non-directory", "Data.bin/../Data.bin"},
    {LINK_ROOT, 32, F2_SYMLINK, "dangling", "Missing"},
    {LINK_ROOT, 33, F2_SYMLINK, "root", "/"},
    {LINK_ROOT, 34, F2_SYMLINK, "badraw", NULL},
    {LINK_ROOT, 35, F2_SYMLINK, "repeat", "./Sub//Nested/../."},
    {LINK_ROOT, 36, F2_SYMLINK, "forbidden-char", "bad:name"},
    {LINK_SUB, 37, F2_SYMLINK, "directory-up", "../"},
    {LINK_ROOT, 38, F2_SYMLINK, "self", "."},
    {LINK_ROOT, 39, F2_SYMLINK, "double-root", "//Sub"},
    {LINK_NESTED, 40, F2_SYMLINK, "outside-dir", "../../Data.bin"},
    {LINK_ROOT, FOLD_DIR, F2_DIR, "Folded", NULL},
    {FOLD_DIR, FOLD_STREET, F2_FILE, "Stra\xC3\x9F" "e.txt", NULL},
    {FOLD_DIR, FOLD_CAFE, F2_FILE, "CAF\xC3\x89.txt", NULL},
    {FOLD_DIR, FOLD_SUBDIR, F2_DIR, "Ma\xC3\x9F" "e", NULL},
    {FOLD_SUBDIR, FOLD_DATA, F2_FILE, "Data.bin", NULL},
    {LINK_ROOT, FOLD_ABSOLUTE_LINK, F2_SYMLINK, "to-fold", "/Folded/MASSE/DATA.BIN"},
    {FOLD_DIR, FOLD_RELATIVE_LINK, F2_SYMLINK, "within", "STRASSE.TXT"},
    {LINK_SUB, PLAIN_STREET, F2_FILE, "Stra\xC3\x9F" "e.txt", NULL},
    {LINK_SUB, PLAIN_FIRST, F2_FILE, "ReadMe.TXT", NULL},
    {LINK_SUB, PLAIN_SECOND, F2_FILE, "README.txt", NULL},
    {FOLD_DIR, FOLD_EXPANDING_DIR, F2_DIR, "E\xCC\x81tage", NULL},
    {FOLD_EXPANDING_DIR, FOLD_EXPANDING_FILE, F2_FILE, "End.txt", NULL},
};

int f2_next(F2_VOLUME *v, const F2_NODE *dir, uint64_t *cursor, F2_ENTRY *out)
{
    UNREFERENCED_PARAMETER(v);
    Check(dir->kind == F2_DIR);
    if (TestLinks) {
        while (*cursor < RTL_NUMBER_OF(links)) {
            size_t index = (size_t)*cursor;
            ++*cursor;
            if (links[index].parent != dir->ino)
                continue;
            out->ino = links[index].ino;
            out->length = (USHORT)strlen(links[index].name);
            memcpy(out->name, links[index].name, out->length + 1u);
            return F2_OK;
        }
        return F2_END;
    }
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
    if (TestLinks) {
        if (ino == LINK_ROOT) {
            out->kind = F2_DIR;
            out->links = 3;
            return F2_OK;
        }
        for (size_t i = 0; i < RTL_NUMBER_OF(links); ++i) {
            if (links[i].ino != ino)
                continue;
            out->kind = links[i].kind;
            out->casefold = ino == FOLD_DIR || ino == FOLD_SUBDIR || ino == FOLD_EXPANDING_DIR;
            out->links = ino == LINK_DATA ? 3 : (out->kind == F2_DIR ? 2 : 1);
            out->size = links[i].target ? (uint64_t)strlen(links[i].target) :
                (out->kind == F2_DIR ? 0 : 14);
            return F2_OK;
        }
        return F2_BAD;
    }
    out->kind = F2_FILE;
    out->size = (uint64_t)ino * 111;
    out->links = 1;
    return F2_OK;
}

int f2_readlink(F2_VOLUME *v, const F2_NODE *node, uint8_t *out, uint32_t capacity, uint32_t *done)
{
    UNREFERENCED_PARAMETER(v);
    Check(TestLinks);
    *done = 0;
    if (node->kind != F2_SYMLINK)
        return F2_UNSUPPORTED;
    for (size_t i = 0; i < RTL_NUMBER_OF(links); ++i) {
        if (links[i].ino != node->ino)
            continue;
        if (!links[i].target || node->size > capacity)
            return F2_BAD;
        *done = (uint32_t)strlen(links[i].target);
        memcpy(out, links[i].target, *done);
        return F2_OK;
    }
    return F2_BAD;
}

NTSTATUS F2Status(F2_VCB *v, int code)
{
    UNREFERENCED_PARAMETER(v);
    if (code == F2_OK)
        return STATUS_SUCCESS;
    if (code == F2_IO)
        return STATUS_IO_DEVICE_ERROR;
    if (code == F2_UNSUPPORTED)
        return STATUS_NOT_SUPPORTED;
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
    TestLinks = TRUE;
    Check(f2_inode(&volume.Fs, LINK_ROOT, &volume.Fs.root) == F2_OK);
    fcb.Node = volume.Fs.root;
    UNICODE_STRING link = RTL_CONSTANT_STRING(L"directory");
    for (size_t i = 0; i < RTL_NUMBER_OF(formats); ++i) {
        Handle();
        RtlInitUnicodeString(&ccb.Name, L"\\");
        ULONG bytes = formats[i].name + link.Length;
        FILE_INFORMATION_CLASS type = formats[i].type;
        Check(RunQ(type, SL_RETURN_SINGLE_ENTRY, bytes, &link) == STATUS_SUCCESS && written == bytes);
        CheckName(link.Buffer, (const WCHAR *)(output + formats[i].name),
                  *(const ULONG *)(output + formats[i].length));
        if (type == FileNamesInformation) continue;
        ULONG attrs = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY;
        Check((((PFILE_DIRECTORY_INFORMATION)output)->FileAttributes & attrs) == attrs);
        if (type == FileDirectoryInformation) continue;
        if (type == FileFullDirectoryInformation || type == FileBothDirectoryInformation ||
            type == FileIdFullDirectoryInformation || type == FileIdBothDirectoryInformation)
            Check(((PFILE_FULL_DIR_INFORMATION)output)->EaSize == IO_REPARSE_TAG_SYMLINK);
        else
            Check(((PFILE_ID_EXTD_DIR_INFORMATION)output)->ReparsePointTag == IO_REPARSE_TAG_SYMLINK);
    }
    Handle();
    RtlInitUnicodeString(&ccb.Name, L"\\");
    BOOLEAN badSeen = FALSE, afterBad = FALSE;
    for (;;) {
        NTSTATUS status = RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL);
        if (status == STATUS_NO_MORE_FILES) break;
        Check(status == STATUS_SUCCESS && written);
        PFILE_FULL_DIR_INFORMATION row = (PFILE_FULL_DIR_INFORMATION)output;
        UNICODE_STRING name = { (USHORT)row->FileNameLength, (USHORT)row->FileNameLength, row->FileName };
        UNICODE_STRING bad = RTL_CONSTANT_STRING(L"badraw");
        if (badSeen) afterBad = TRUE;
        if (RtlEqualUnicodeString(&name, &bad, FALSE)) {
            Check(row->EaSize == IO_REPARSE_TAG_SYMLINK && !(row->FileAttributes & FILE_ATTRIBUTE_DIRECTORY));
            badSeen = TRUE;
        }
    }
    Check(afterBad && !allocations);
    TestLinks = FALSE;
    puts("PASS 12 exact-sized WDK layouts for files and directory links, including enumeration past a bad target.");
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
    ULONG required = FILE_READ_ONLY_VOLUME | FILE_CASE_SENSITIVE_SEARCH |
                     FILE_SUPPORTS_HARD_LINKS | FILE_SUPPORTS_REPARSE_POINTS;
    Check((fs->FileSystemAttributes & required) == required);
    Check((fs->FileSystemAttributes & FILE_PERSISTENT_ACLS) == 0);

    disk.SectorSize = 4096;
    Check(F2QueryVolume(&volume, FileFsSizeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    PFILE_FS_SIZE_INFORMATION size = (PFILE_FS_SIZE_INFORMATION)output;
    Check(size->BytesPerSector == 4096 && size->SectorsPerAllocationUnit == 1 &&
          size->AvailableAllocationUnits.QuadPart == 0 && size->TotalAllocationUnits.QuadPart == 32768);
}

static NTSTATUS ResolvePath(PCWSTR path, PFILE_OBJECT relative, UCHAR flags, ULONG options,
    F2_CCB *link, F2_NODE *node)
{
    FILE_OBJECT object = {0};
    IO_STACK_LOCATION stack = {0};
    RtlInitUnicodeString(&object.FileName, path);
    object.RelatedFileObject = relative;
    stack.FileObject = &object;
    stack.Flags = flags;
    stack.Parameters.Create.Options = options;
    RtlZeroMemory(link, sizeof(*link));
    return F2Resolve(&volume, &stack, link, node);
}

static void ReleasePath(F2_CCB *link)
{
    if (link->Name.Buffer)
        Free(link->Name.Buffer, F2_TAG);
    if (link->LinkTarget.Buffer)
        Free(link->LinkTarget.Buffer, F2_TAG);
}

static void CheckPath(PCWSTR path, PCWSTR name, ULONG ino, ULONG kind, ULONG count)
{
    F2_CCB resolved;
    F2_NODE node;
    Check(ResolvePath(path, NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS);
    Check(!resolved.Volume && !resolved.LinkTarget.Buffer);
    CheckName(name, resolved.Name.Buffer, resolved.Name.Length);
    Check(node.ino == ino && node.kind == kind && node.links == count);
    ReleasePath(&resolved);
    Check(allocations == 0);
}

static void CheckPathError(PCWSTR path, UCHAR flags, NTSTATUS expected)
{
    F2_CCB resolved;
    F2_NODE node;
    NTSTATUS status = ResolvePath(path, NULL, flags, 0, &resolved, &node);
    if (status != expected)
        fprintf(stderr, "Resolve %ls returned %08lx, expected %08lx\n",
            path, (unsigned long)status, (unsigned long)expected);
    Check(status == expected);
    ReleasePath(&resolved);
    Check(allocations == 0);
}

static void Reparse(PCWSTR name, PCWSTR target, PCWSTR substitute, BOOLEAN directory)
{
    F2_CCB resolved;
    F2_NODE node;
    Check(ResolvePath(name, NULL, 0, FILE_OPEN_REPARSE_POINT, &resolved, &node) == STATUS_SUCCESS);
    Check(node.kind == F2_SYMLINK && resolved.LinkDirectory == directory);
    CheckName(name, resolved.Name.Buffer, resolved.Name.Length);
    CheckName(target, resolved.LinkTarget.Buffer, resolved.LinkTarget.Length);

    F2_FCB link = {0};
    link.Node = node;
    resolved.Fcb = &link;
    Check(F2QueryFile(&volume, &resolved, &file, FileAttributeTagInformation, output, sizeof(output),
        &written) == STATUS_SUCCESS);
    const FILE_ATTRIBUTE_TAG_INFORMATION *attr = (const FILE_ATTRIBUTE_TAG_INFORMATION *)output;
    ULONG expectedAttrs = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_REPARSE_POINT;
    if (directory)
        expectedAttrs |= FILE_ATTRIBUTE_DIRECTORY;
    Check(attr->FileAttributes == expectedAttrs && attr->ReparseTag == IO_REPARSE_TAG_SYMLINK);

    memset(output, 0xaa, sizeof(output));
    Check(F2GetReparse(&resolved, output, sizeof(output), &written) == STATUS_SUCCESS);
    const REPARSE_DATA_BUFFER *data = (const REPARSE_DATA_BUFFER *)output;
    ULONG total = (ULONG)written;
    ULONG pathStart = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
    Check(total > pathStart && total <= sizeof(output));
    Check(data->ReparseTag == IO_REPARSE_TAG_SYMLINK &&
        data->ReparseDataLength + REPARSE_DATA_BUFFER_HEADER_SIZE == total && !data->Reserved);
    Check(data->SymbolicLinkReparseBuffer.Flags == SYMLINK_FLAG_RELATIVE);
    USHORT offset = data->SymbolicLinkReparseBuffer.SubstituteNameOffset;
    USHORT bytes = data->SymbolicLinkReparseBuffer.SubstituteNameLength;
    Check((offset | bytes) % sizeof(WCHAR) == 0 && pathStart + offset + bytes <= total);
    CheckName(substitute, data->SymbolicLinkReparseBuffer.PathBuffer + offset / sizeof(WCHAR), bytes);
    offset = data->SymbolicLinkReparseBuffer.PrintNameOffset;
    bytes = data->SymbolicLinkReparseBuffer.PrintNameLength;
    Check((offset | bytes) % sizeof(WCHAR) == 0 && pathStart + offset + bytes <= total);
    CheckName(substitute, data->SymbolicLinkReparseBuffer.PathBuffer + offset / sizeof(WCHAR), bytes);
    for (ULONG i = total; i < sizeof(output); ++i)
        Check(output[i] == 0xaa);

    memset(output, 0xaa, sizeof(output));
    Check(F2GetReparse(&resolved, output, total - 1, &written) == STATUS_BUFFER_TOO_SMALL && !written);
    for (ULONG i = total - 1; i < sizeof(output); ++i)
        Check(output[i] == 0xaa);
    ReleasePath(&resolved);
    Check(allocations == 0);
}

static void UnresolvedReparse(PCWSTR name)
{
    F2_CCB resolved;
    F2_FCB link = {0};
    Check(ResolvePath(name, NULL, 0, FILE_OPEN_REPARSE_POINT, &resolved, &link.Node) == STATUS_SUCCESS);
    Check(link.Node.kind == F2_SYMLINK && !resolved.LinkDirectory && !resolved.LinkTarget.Buffer);
    resolved.Fcb = &link;
    Check(F2GetReparse(&resolved, output, sizeof(output), &written) ==
        STATUS_REPARSE_POINT_NOT_RESOLVED && !written);
    ReleasePath(&resolved);
    Check(allocations == 0);
}

static void Paths(void)
{
    static VPB testVpb;
    TestLinks = TRUE;
    Check(f2_inode(&volume.Fs, LINK_ROOT, &volume.Fs.root) == F2_OK);
    volume.Vpb = &testVpb;
    CheckPath(L"\\", L"\\", LINK_ROOT, F2_DIR, 3);
    CheckPath(L"\\alias.bin", L"\\Alias.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\Sub\\Hard.bin", L"\\Sub\\Hard.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\REL", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\absolute", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\chain", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\directory\\child", L"\\Sub\\Nested\\Child", LINK_CHILD, F2_FILE, 1);
    CheckPath(L"\\directory\\outside-dir", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\root\\Sub", L"\\Sub", LINK_SUB, F2_DIR, 2);
    CheckPath(L"\\repeat", L"\\Sub", LINK_SUB, F2_DIR, 2);

    CheckPathError(L"\\loop1", 0, STATUS_REPARSE_POINT_NOT_RESOLVED);
    CheckPathError(L"\\escape", 0, STATUS_ACCESS_DENIED);
    CheckPathError(L"\\badutf8", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\winpath", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\double-root", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\forbidden-char", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\non-directory", 0, STATUS_NOT_A_DIRECTORY);
    CheckPathError(L"\\wrongcase", 0, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\dangling", 0, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\REL", SL_CASE_SENSITIVE, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\badraw", 0, STATUS_FILE_CORRUPT_ERROR);

    F2_CCB parent, resolved;
    F2_FCB parentFcb = {0};
    F2_NODE node;
    Check(ResolvePath(L"\\directory", NULL, 0, 0, &parent, &parentFcb.Node) == STATUS_SUCCESS);
    parent.Fcb = &parentFcb;
    FILE_OBJECT relative = {0};
    relative.Vpb = volume.Vpb;
    relative.FsContext = &parentFcb;
    relative.FsContext2 = &parent;
    Check(ResolvePath(L"child", &relative, 0, 0, &resolved, &node) == STATUS_SUCCESS);
    CheckName(L"\\Sub\\Nested\\Child", resolved.Name.Buffer, resolved.Name.Length);
    Check(node.ino == LINK_CHILD);
    ReleasePath(&resolved);
    F2_FCB link = {0};
    Check(ResolvePath(L"outside-dir", &relative, 0, FILE_OPEN_REPARSE_POINT, &resolved, &link.Node)
          == STATUS_SUCCESS);
    resolved.Fcb = &link;
    Check(resolved.ThroughLink && resolved.LinkTarget.Buffer);
    Check(F2GetReparse(&resolved, output, sizeof(output), &written) ==
        STATUS_REPARSE_POINT_NOT_RESOLVED && !written);
    ReleasePath(&resolved);
    ReleasePath(&parent);
    Check(ResolvePath(L"\\", NULL, 0, 0, &parent, &parentFcb.Node) == STATUS_SUCCESS);
    parent.Fcb = &parentFcb;
    Check(ResolvePath(L"\\badraw", NULL, 0, FILE_OPEN_REPARSE_POINT, &resolved, &link.Node)
          == STATUS_SUCCESS);
    resolved.Fcb = &link;
    BOOLEAN directory = TRUE;
    Check(F2LinkDirectory(&volume, &parent, &link.Node, &directory) == STATUS_SUCCESS && !directory);
    Check(F2GetReparse(&resolved, output, sizeof(output), &written) == STATUS_FILE_CORRUPT_ERROR && !written);
    ReleasePath(&resolved);
    ReleasePath(&parent);
    Check(allocations == 0);

    Reparse(L"\\absolute", L"\\Data.bin", L"Data.bin", FALSE);
    Reparse(L"\\Sub\\up", L"\\Data.bin", L"..\\Data.bin", FALSE);
    Reparse(L"\\directory", L"\\Sub\\Nested", L"Sub\\Nested", TRUE);
    Reparse(L"\\Sub\\directory-up", L"\\", L"..", TRUE);
    Reparse(L"\\self", L"\\", L".", TRUE);
    UnresolvedReparse(L"\\dangling");
    UnresolvedReparse(L"\\loop1");
    UnresolvedReparse(L"\\escape");
    TestLinks = FALSE;
    puts("PASS WDK path resolution, hard link identities, scoped symbolic links, and reparse data.");
}

static void CheckNameQuery(PCWSTR pattern, PCWSTR expected, ULONG ino)
{
    UNICODE_STRING search;
    RtlInitUnicodeString(&search, pattern);
    NTSTATUS status = RunQ(FileIdExtdDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), &search);
    if (expected == NULL) {
        Check(status == STATUS_NO_SUCH_FILE && written == 0);
        return;
    }
    Check(status == STATUS_SUCCESS && written != 0);
    PFILE_ID_EXTD_DIR_INFORMATION row = (PFILE_ID_EXTD_DIR_INFORMATION)output;
    ULONG id;
    memcpy(&id, &row->FileId, sizeof(id));
    Check(id == ino && row->NextEntryOffset == 0);
    CheckName(expected, row->FileName, row->FileNameLength);
    Check(RunQ(FileIdExtdDirectoryInformation, SL_RETURN_SINGLE_ENTRY,
               sizeof(output), NULL) == STATUS_NO_MORE_FILES && written == 0);
}

static void Casefold(void)
{
    TestLinks = TRUE;
    Check(f2_inode(&volume.Fs, LINK_ROOT, &volume.Fs.root) == F2_OK);
    CheckPath(L"\\Folded\\STRASSE.TXT", L"\\Folded\\Stra\u00DFe.txt", FOLD_STREET, F2_FILE, 1);
    CheckPath(L"\\Folded\\cafe\u0301.txt", L"\\Folded\\CAF\u00C9.txt", FOLD_CAFE, F2_FILE, 1);
    CheckPath(L"\\Folded\\MASSE\\DATA.BIN", L"\\Folded\\Ma\u00DFe\\Data.bin", FOLD_DATA, F2_FILE, 1);
    CheckPath(L"\\Folded\\\u00C9TAGE\\END.TXT", L"\\Folded\\E\u0301tage\\End.txt",
              FOLD_EXPANDING_FILE, F2_FILE, 1);
    CheckPath(L"\\Folded\\strasse.txt", L"\\Folded\\Stra\u00DFe.txt", FOLD_STREET, F2_FILE, 1);
    CheckPathError(L"\\Folded\\STRASSE.TXT", SL_CASE_SENSITIVE, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPath(L"\\Sub\\Stra\u00DFe.TXT", L"\\Sub\\Stra\u00DFe.txt", PLAIN_STREET, F2_FILE, 1);
    CheckPathError(L"\\Sub\\STRASSE.TXT", 0, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\Sub\\readme.txt", 0, STATUS_OBJECT_NAME_COLLISION);
    CheckPath(L"\\Sub\\README.txt", L"\\Sub\\README.txt", PLAIN_SECOND, F2_FILE, 1);

    CheckPath(L"\\to-fold", L"\\Folded\\Ma\u00DFe\\Data.bin", FOLD_DATA, F2_FILE, 1);
    CheckPath(L"\\Folded\\within", L"\\Folded\\Stra\u00DFe.txt", FOLD_STREET, F2_FILE, 1);
    Reparse(L"\\Folded\\within", L"\\Folded\\Stra\u00DFe.txt", L"Stra\u00DFe.txt", FALSE);

    Check(f2_inode(&volume.Fs, FOLD_DIR, &fcb.Node) == F2_OK);
    Handle();
    Check(F2QueryFile(&volume, &ccb, &file, FileCaseSensitiveInformation, output,
                      sizeof(output), &written) == STATUS_SUCCESS);
    Check(written == sizeof(FILE_CASE_SENSITIVE_INFORMATION) &&
          ((PFILE_CASE_SENSITIVE_INFORMATION)output)->Flags == 0);
    CheckNameQuery(L"STRASSE.TXT", L"Stra\u00DFe.txt", FOLD_STREET);
    Handle();
    CheckNameQuery(L"cafe\u0301.txt", L"CAF\u00C9.txt", FOLD_CAFE);
    Handle();
    file.Flags |= FO_OPENED_CASE_SENSITIVE;
    CheckNameQuery(L"STRASSE.TXT", NULL, 0);
    Handle();
    CheckNameQuery(L"Stra\u00DFe.txt", L"Stra\u00DFe.txt", FOLD_STREET);
    file.Flags &= ~FO_OPENED_CASE_SENSITIVE;
    Handle();
    CheckNameQuery(L"*.BIN", NULL, 0);
    Handle();
    CheckNameQuery(L"Str*.txt", L"Stra\u00DFe.txt", FOLD_STREET);

    Check(f2_inode(&volume.Fs, LINK_SUB, &fcb.Node) == F2_OK);
    Handle();
    Check(F2QueryFile(&volume, &ccb, &file, FileCaseSensitiveInformation, output,
                      sizeof(output), &written) == STATUS_SUCCESS);
    Check(written == sizeof(FILE_CASE_SENSITIVE_INFORMATION) &&
          ((PFILE_CASE_SENSITIVE_INFORMATION)output)->Flags == FILE_CS_FLAG_CASE_SENSITIVE_DIR);
    CheckNameQuery(L"STRASSE.TXT", NULL, 0);
    Handle();
    CheckNameQuery(L"Stra\u00DFe.TXT", L"Stra\u00DFe.txt", PLAIN_STREET);
    Handle();
    Check(allocations == 0);
    TestLinks = FALSE;
    puts("PASS WDK casefold lookup, preserved spelling, relative and absolute link targets, and directory queries.");
}

int main(void)
{
    volume.Target = &disk;
    fcb.Node.kind = F2_DIR;
    Names();
    DirectoryFormats();
    Directory();
    Attributes();
    Paths();
    Casefold();
    puts("PASS  WDK query object and NTDLL string routines. UTF-8, name filtering, directory flags, case, pagination, boundary lengths, SEH and file/volume attributes.");
    return 0;
}
