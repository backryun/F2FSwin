/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The searches below change the directories behind them, so path.c must not
 * remember anything unless a test asks for it. */
#define F2FindChild FindChild
#define F2KeepChild KeepChild
#include "../children.c"
#undef F2FindChild
#undef F2KeepChild
static BOOLEAN useChildren;

BOOLEAN F2FindChild(const F2_VCB *v, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, F2_NODE *node)
{
    return useChildren && FindChild(v, parent, sensitive, name, node);
}

VOID F2KeepChild(F2_VCB *v, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, const F2_NODE *node)
{
    if (useChildren) KeepChild(v, parent, sensitive, name, node);
}

#define Check(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

DECLSPEC_IMPORT BOOLEAN NTAPI RtlIsNameInUnUpcasedExpression(PUNICODE_STRING, PUNICODE_STRING, BOOLEAN, PWCH);
DECLSPEC_IMPORT ULONG NTAPI RtlGetFullPathName_U(PCWSTR, ULONG, PWSTR, PWSTR *);
static SIZE_T allocations;
static ULONG failAllocation;

static PVOID NTAPI Alloc(POOL_FLAGS flags, SIZE_T size, ULONG tag)
{
    UNREFERENCED_PARAMETER(flags);
    Check(tag == F2_TAG);
    if (failAllocation && !--failAllocation) return NULL;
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

/* Counts the shared owners, or -1 for the exclusive one. */
static LONG pushLock;
static VOID FASTCALL LockShared(PEX_PUSH_LOCK lock, ULONG flags) { Check(lock && !flags && pushLock >= 0); ++pushLock; }
static VOID FASTCALL UnlockShared(PEX_PUSH_LOCK lock, ULONG flags) { Check(lock && !flags && pushLock > 0); --pushLock; }
static VOID FASTCALL LockExclusive(PEX_PUSH_LOCK lock, ULONG flags) { Check(lock && !flags && !pushLock); pushLock = -1; }
static VOID FASTCALL UnlockExclusive(PEX_PUSH_LOCK lock, ULONG flags) { Check(lock && !flags && pushLock == -1); pushLock = 0; }
VOID (FASTCALL *__imp_ExAcquirePushLockSharedEx)(PEX_PUSH_LOCK, ULONG) = LockShared;
VOID (FASTCALL *__imp_ExReleasePushLockSharedEx)(PEX_PUSH_LOCK, ULONG) = UnlockShared;
VOID (FASTCALL *__imp_ExAcquirePushLockExclusiveEx)(PEX_PUSH_LOCK, ULONG) = LockExclusive;
VOID (FASTCALL *__imp_ExReleasePushLockExclusiveEx)(PEX_PUSH_LOCK, ULONG) = UnlockExclusive;
PVOID (NTAPI *__imp_ExAllocatePool2)(POOL_FLAGS, SIZE_T, ULONG) = Alloc;
VOID (NTAPI *__imp_ExFreePoolWithTag)(PVOID, ULONG) = Free;
BOOLEAN (NTAPI *__imp_FsRtlIsNameInUnUpcasedExpression)(PUNICODE_STRING, PUNICODE_STRING, BOOLEAN, PWCH) = Match;

static const char *rows[] = {"a.txt", "bad:ads", "\xED\x95\x9C\xEA\xB8\x80.txt",
                             "e\xF0\x9F\x99\x82.txt", "last.bin"};

enum {
    LINK_ROOT = 3, LINK_SUB, LINK_NESTED, LINK_DATA, LINK_CHILD,
    FOLD_DIR = 60, FOLD_STREET, FOLD_CAFE, FOLD_SUBDIR, FOLD_DATA,
    FOLD_ABSOLUTE_LINK, FOLD_RELATIVE_LINK, PLAIN_STREET, PLAIN_FIRST, PLAIN_SECOND,
    FOLD_EXPANDING_DIR, FOLD_EXPANDING_FILE,
    ODD_DIR = 80, ODD_COLON, ODD_CHILD, ODD_LITERAL, ODD_DOT, ODD_DEVICE, ODD_BYTES, ODD_LINK,
    ODD_FOLDED, ODD_FOLDED_BYTES
};
static BOOLEAN TestLinks;
static ULONG corruptIno;
static UCHAR syntheticType = F2_DENTRY_REGULAR;
static ULONG largeDir;
static ULONG nextCalls, probeCalls, syntheticCount, failNext, inodeCalls, failInode;
static int probeResult = F2_END;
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
    {LINK_ROOT, ODD_DIR, F2_DIR, "odd?", NULL},
    {ODD_DIR, ODD_COLON, F2_FILE, "a:b", NULL},
    {ODD_DIR, ODD_LITERAL, F2_FILE, "a\xEF\x80\xBA" "b", NULL}, /* U+F03A on disk */
    {ODD_DIR, ODD_DOT, F2_DIR, "end.", NULL},
    {ODD_DOT, ODD_CHILD, F2_FILE, "x*y", NULL},
    {ODD_DIR, ODD_DEVICE, F2_FILE, "con.txt", NULL},
    {ODD_DIR, ODD_BYTES, F2_FILE, "\xB0\xA1", NULL},
    {ODD_DIR, ODD_LINK, F2_SYMLINK, "to|end", "end./x*y"},
    {FOLD_DIR, ODD_FOLDED, F2_FILE, "CAF\xC3\x89: menu", NULL},
    {FOLD_DIR, ODD_FOLDED_BYTES, F2_FILE, "RAW\xFF", NULL},
};
static UCHAR lastProbe[F2_NAME_MAX], lastKey[F2_NAME_MAX];
static ULONG lastProbeLength, lastKeyLength;

int f2_lookup_exact(F2_VOLUME *v, const F2_NODE *dir, const uint8_t *name, uint32_t length,
                    const uint8_t *key, uint32_t keyLength, F2_ENTRY *out)
{
    UNREFERENCED_PARAMETER(v);
    ++probeCalls;
    Check(length && length <= F2_NAME_MAX && keyLength && keyLength <= F2_NAME_MAX);
    memcpy(lastProbe, name, lastProbeLength = length);
    memcpy(lastKey, key, lastKeyLength = keyLength);
    if (probeResult == F2_OK) {
        Check(dir->ino == LINK_ROOT && length == 8 && keyLength == length &&
              !memcmp(key, "Data.bin", length) && !memcmp(name, key, length));
        out->ino = LINK_DATA;
        out->length = (USHORT)length;
        memcpy(out->name, name, length);
    }
    return probeResult;
}

/* A damaged tree. The root and every directory of the ladder contain two
 * names for the next one, so only skipping known directories ends it. */
#define LADDER 100u
#define LADDER_BASE 40000000u
static BOOLEAN ladder;

/* A root whose names come and go. */
#define MODEL_INO 5000000u
static struct { UCHAR Raw[12]; ULONG Bytes, Ino; } model[800];
static ULONG modelCount;
static BOOLEAN modelled;
/* Synthetic entries: make every nth an empty directory, or give all of them
 * the longest name and one inode number. */
static ULONG syntheticDirs, syntheticIno;

int f2_next(F2_VOLUME *v, const F2_NODE *dir, uint64_t *cursor, F2_ENTRY *out)
{
    UNREFERENCED_PARAMETER(v);
    Check(dir->kind == F2_DIR);
    ++nextCalls;
    if (failNext && !--failNext) return F2_IO;
    out->type = 0;
    if (ladder) {
        ULONG next = dir->ino == LINK_ROOT ? LADDER_BASE : dir->ino + 1;
        if (*cursor == 2 || next == LADDER_BASE + LADDER) return F2_END;
        out->ino = next;
        out->length = 1;
        out->name[0] = (UCHAR)('a' + *cursor);
        out->type = F2_DENTRY_DIRECTORY;
        ++*cursor;
        return F2_OK;
    }
    if (modelled && dir->ino == LINK_ROOT) {
        if (*cursor >= modelCount) return F2_END;
        out->ino = model[*cursor].Ino;
        out->length = (USHORT)model[*cursor].Bytes;
        memcpy(out->name, model[*cursor].Raw, out->length);
        ++*cursor;
        return F2_OK;
    }
    if (syntheticCount) {
        if (*cursor >= syntheticCount || (syntheticDirs && dir->ino != LINK_ROOT)) return F2_END;
        if (syntheticIno) {
            out->ino = syntheticIno;
            out->length = F2_NAME_MAX;
            memset(out->name, 'x', F2_NAME_MAX);
            out->type = F2_DENTRY_REGULAR;
            ++*cursor;
            return F2_OK;
        }
        out->ino = (ULONG)*cursor + 1000;
        out->length = (USHORT)sprintf_s((char *)out->name, sizeof(out->name), "n%08lu", out->ino);
        out->type = syntheticDirs && !(out->ino % syntheticDirs) ? F2_DENTRY_DIRECTORY : syntheticType;
        ++*cursor;
        return F2_OK;
    }
    if (TestLinks) {
        while (*cursor < RTL_NUMBER_OF(links)) {
            size_t index = (size_t)*cursor;
            ++*cursor;
            if (links[index].parent != dir->ino)
                continue;
            out->ino = links[index].ino;
            out->type = links[index].kind == F2_SYMLINK ? F2_DENTRY_SYMLINK : (uint8_t)links[index].kind;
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

static BOOLEAN EaMode;
static int EaError;

int f2_xattrs(F2_VOLUME *v, const F2_NODE *node, uint8_t *storage, uint32_t capacity, uint32_t *used)
{
    static const UCHAR records[] = {
        1,2,3,0,'a','1','x',0,'z',0,0,0,
        4,3,1,0,'a','1','b','!', /* private namespace */
        1,1,0,0,'A',0,0,0,
        1,8,4,0,'~','/',0xc3,0xa9,'.','_','-','0','l','a','s','t'
    };
    UNREFERENCED_PARAMETER(v);
    Check(EaMode && node->ino == 10 && capacity >= sizeof(records));
    *used = 0;
    if (EaError) return EaError;
    memcpy(storage, records, sizeof(records));
    *used = sizeof(records);
    return F2_OK;
}

int f2_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out)
{
    UNREFERENCED_PARAMETER(v);
    ++inodeCalls;
    if (failInode && !--failInode) return F2_IO;
    if (corruptIno && ino == corruptIno) return F2_BAD;
    memset(out, 0, sizeof(*out));
    out->ino = ino;
    if (ladder) {
        out->kind = F2_DIR;
        out->links = 2;
        return F2_OK;
    }
    if (modelled && ino >= MODEL_INO) {
        out->kind = F2_FILE;
        out->links = 1;
        return F2_OK;
    }
    if (syntheticCount && ino >= 1000 && ino - 1000 < syntheticCount) {
        out->kind = syntheticDirs && !(ino % syntheticDirs) ? F2_DIR : F2_FILE;
        out->links = 1;
        return F2_OK;
    }
    if (EaMode && ino == 10) out->xattr_words = 50;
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
                (out->kind == F2_DIR ? (ino == largeDir ? 40960 : 0) : 14);
            return F2_OK;
        }
        return F2_BAD;
    }
    out->kind = F2_FILE;
    out->size = (uint64_t)ino * 111;
    out->mtime = -1;
    out->links = 1;
    return F2_OK;
}

static ULONG batchCalls;
static int batchError;
static BOOLEAN adjacent;
static BOOLEAN inlineBatch, directBatch, failPayload;

static void EmitInode(F2_STORE_INODE store, void *context, F2_NODE *node)
{
    static UCHAR payload[2048];
    if (directBatch) {
        F2_DIRECT direct = {{node->ino, node->ino + 1, 0, 0}};
        node->size = 8192;
        node->addresses = 800;
        store(context, node, 1, NULL, &direct);
        return;
    }
    if (!inlineBatch) {
        store(context, node, 1, NULL, NULL);
        return;
    }
    node->size = sizeof(payload);
    node->block = node->ino + 4000;
    node->inline_data = 1;
    node->data_start = 400;
    node->addresses = 800;
    node->xattr_words = 50;
    memset(payload, (int)(node->ino & 255), sizeof(payload));
    memcpy(payload, &node->ino, sizeof(node->ino));
    if (failPayload) {
        failAllocation = 1;
        failPayload = FALSE;
    }
    store(context, node, 1, payload, NULL);
    memset(payload, 0xDD, sizeof(payload)); /* The transfer buffer is transient. */
}

int f2_list_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out, F2_STORE_INODE store, void *context)
{
    int status = f2_inode(v, ino, out);
    if (status == F2_OK && (inlineBatch || directBatch)) EmitInode(store, context, out);
    return status;
}

static int UnusedRead(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    (void)context; (void)block; (void)count; (void)out;
    Check(FALSE);
    return F2_IO;
}

int f2_inode_batch(F2_VOLUME *v, uint32_t ino, uint8_t *buffer, uint32_t units,
                   F2_STORE_INODE store, void *context)
{
    (void)v; (void)buffer; (void)units;
    ++batchCalls;
    if (batchError) return batchError;
    F2_NODE node = {0};
    node.kind = F2_FILE;
    node.links = 1;
    node.ino = ino;
    EmitInode(store, context, &node);
    if (adjacent && ino % F2_INODE_GROUP != F2_INODE_GROUP - 1) {
        ++node.ino;
        EmitInode(store, context, &node);
    }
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

/* Stand in for write.c and the write engine. */
BOOLEAN F2IsReadOnly(const F2_NODE *node)
{
    return node->kind == F2_FILE && !(node->mode & 0222);
}

uint64_t f2_free_blocks(const F2_WRITER *w)
{
    return *(const uint64_t *)w;
}

static F2_VCB volume;
static F2_FCB fcb;
static F2_CCB ccb;
static DEVICE_OBJECT disk;
static FILE_OBJECT file;
static IO_STACK_LOCATION irp;
static IRP request;

/* Stand in for the dispatch code. The callback plays other requests that
 * run while a walk has released Gate. */
static ULONG yieldAt, cancelAt;
static NTSTATUS yieldStatus;
static void (*meanwhile)(void);

NTSTATUS F2YieldGate(F2_VCB *v, const F2_CCB *c, PIRP packet, ULONGLONG *since, BOOLEAN *released)
{
    Check(v == &volume && c && packet == &request && since);
    *released = FALSE;
    if (cancelAt && !--cancelAt) return STATUS_CANCELLED;
    if (!yieldAt || --yieldAt) return STATUS_SUCCESS;
    *released = TRUE;
    if (meanwhile) meanwhile();
    return yieldStatus;
}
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

static NTSTATUS Decode(const void *bytes, size_t length, UNICODE_STRING *name)
{
    static F2_ENTRY entry;
    entry.length = (USHORT)length;
    memcpy(entry.name, bytes, length);
    return F2DecodeName(&entry, name);
}

/* The name must also survive Win32 path normalization and return to its bytes. */
static void RoundTrip(const void *bytes, size_t length, UNICODE_STRING *name)
{
    static WCHAR path[F2_NAME_MAX + 4], full[F2_NAME_MAX + 8];
    UCHAR raw[F2_NAME_MAX];
    Check(Decode(bytes, length, name) == STATUS_SUCCESS && name->Length);
    ULONG units = name->Length / sizeof(WCHAR);
    Check(units <= F2_NAME_MAX);
    Check(F2EncodeName(name, raw) == length && !memcmp(raw, bytes, length));
    memcpy(path, L"Q:\\", 3 * sizeof(WCHAR));
    memcpy(path + 3, name->Buffer, name->Length);
    path[3 + units] = 0;
    Check(RtlGetFullPathName_U(path, sizeof(full), full, NULL) == (3 + units) * sizeof(WCHAR) &&
          !wcscmp(path, full));
}

static void Names(void)
{
    F2_ENTRY entry = {0};
    WCHAR buffer[F2_NAME_MAX];
    UNICODE_STRING s = {0, sizeof(buffer), buffer};
    static const struct { const char *raw; PCWSTR name; } odd[] = {
        {"a:b", L"a\xF03A" L"b"},
        {"why?.txt", L"why\xF03F.txt"}, {"<|>\"*", L"\xF03C\xF07C\xF03E\xF022\xF02A"},
        {"x\\z", L"x\xF05Cz"}, {"tab\there", L"tab\xF009here"},
        {"end.", L"end\xF02E"}, {"end ", L"end\xF020"}, {"x. ", L"x.\xF020"}, {"...", L"..\xF02E"},
        {" lead", L" lead"}, {".bashrc", L".bashrc"},
        {"con.txt", L"co\xF06E.txt"}, {"COM\xC2\xB9.ext", L"CO\xF04D\u00B9.ext"},
        {"PRN .txt", L"PR\xF04E .txt"}, {"nul", L"nu\xF06C"}, {"nul.", L"nul\xF02E"},
        {"CONIN$", L"CO\xF04EIN$"}, {"aux:", L"aux\xF03A"}, {"console", L"console"}, {"com0", L"co\xF06D" L"0"}, {"com10", L"com10"},
        {"\xFF", L"\xF0FF"}, {"\xED\xA0\x80", L"\xF0ED\xF0A0\xF080"}, {"\xC0\x80", L"\xF0C0\xF080"},
        {"\xB0\xA1\xED\x95\x9C", L"\xF0B0\xF0A1\uD55C"}, {"\xF0\x9F\x99", L"\xF0F0\xF09F\xF099"},
        {"?\xF0\x9F\x99\x82", L"\xF03F\xD83D\xDE42"},
        {"a\xEF\x80\xBA" "b", L"a\xF0EF\xF080\xF0BA" L"b"}, /* U+F03A itself */
        {"\xEF\x80\x80\xEF\x84\x80", L"\xF000\xF100"} /* outside the substitute range */
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(odd); ++i) {
        RoundTrip(odd[i].raw, strlen(odd[i].raw), &s);
        CheckName(odd[i].name, s.Buffer, s.Length);
    }
    const struct { const char *raw; USHORT length; } invalid[] = {
        {".", 1}, {"..", 2}, {"x/y", 3}, {"/", 1}, {"x\0y", 3}, {"", 0}
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(invalid); ++i)
        Check(Decode(invalid[i].raw, invalid[i].length, &s) == STATUS_OBJECT_NAME_INVALID && !s.Length);
    s.MaximumLength -= sizeof(WCHAR);
    Check(Decode("a", 1, &s) == STATUS_OBJECT_NAME_INVALID);
    s.MaximumLength += sizeof(WCHAR);

    /* Every one- and two-byte name, then random longer ones up to the limit. */
    UCHAR raw[F2_NAME_MAX + 1];
    ULONG seed = 0x7381, tested = 0;
    for (ULONG value = 1; value < 0x10000; ++value) {
        raw[0] = (UCHAR)value;
        raw[1] = (UCHAR)(value >> 8);
        ULONG length = raw[1] ? 2u : 1u;
        if (!raw[0] || raw[0] == '/' || raw[1] == '/' || (raw[0] == '.' && (length == 1 || raw[1] == '.')))
            continue;
        RoundTrip(raw, length, &s);
        ++tested;
    }
    static const UCHAR alphabet[] = "ab. :?*COMcon1$\xEF\x80\xBA\xED\x95\x9C\xF0\x9F\x99\x82\xFF\x01";
    for (ULONG i = 0; i < 200000; ++i) {
        ULONG length = i % 16 ? 3 + RtlRandomEx(&seed) % 14 : F2_NAME_MAX;
        for (ULONG j = 0; j < length; ++j) raw[j] = alphabet[RtlRandomEx(&seed) % (sizeof(alphabet) - 1)];
        RoundTrip(raw, length, &s);
        ++tested;
    }
    /* Windows names too long for a directory entry cannot exist on disk. */
    for (ULONG i = 0; i < F2_NAME_MAX; ++i) buffer[i] = i < 85 ? 0xD55C : 0xF03A;
    s.Length = 85 * sizeof(WCHAR);
    Check(F2EncodeName(&s, raw) == 255);
    s.Length += sizeof(WCHAR);
    Check(!F2EncodeName(&s, raw));
    buffer[0] = 0xD800;
    s.Length = sizeof(WCHAR);
    Check(!F2EncodeName(&s, raw));
    s.Length = 0;
    Check(!F2EncodeName(&s, raw));
    printf("PASS %lu Linux names have distinct reversible Windows spellings that survive path normalization.\n", tested);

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
        if (formats[i].type != FileNamesInformation)
            Check(((PFILE_DIRECTORY_INFORMATION)output)->LastWriteTime.QuadPart == 116444735999999999LL);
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

/* Every directory but the root starts with these two. */
static void SkipDots(UNICODE_STRING *pattern)
{
    static const PCWSTR names[] = {L".", L".."};
    for (ULONG i = 0; i < 2; ++i) {
        Check(RunQ(FileIdBothDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), i ? NULL : pattern) ==
              STATUS_SUCCESS);
        PFILE_ID_BOTH_DIR_INFORMATION row = (PFILE_ID_BOTH_DIR_INFORMATION)output;
        CheckName(names[i], row->FileName, row->FileNameLength);
        Check(FlagOn(row->FileAttributes, FILE_ATTRIBUTE_DIRECTORY) && !row->NextEntryOffset && row->FileIndex == i + 1 &&
              row->FileId.QuadPart == (LONGLONG)(i ? ccb.ParentIno : fcb.Node.ino));
    }
}

static void DotEntries(void)
{
    UNICODE_STRING text = RTL_CONSTANT_STRING(L"*.txt"), all = RTL_CONSTANT_STRING(L"*"), missing = RTL_CONSTANT_STRING(L"x");
    PFILE_NAMES_INFORMATION name = (PFILE_NAMES_INFORMATION)output;
    TestLinks = TRUE;
    Check(f2_inode(&volume.Fs, LINK_ROOT, &volume.Fs.root) == F2_OK);
    fcb.Node = volume.Fs.root;
    Handle();
    Check(RunQ(FileNamesInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    CheckName(L"Data.bin", name->FileName, name->FileNameLength);

    Check(f2_inode(&volume.Fs, LINK_SUB, &fcb.Node) == F2_OK);
    Handle();
    ccb.ParentIno = LINK_ROOT;
    SkipDots(&all);
    Check(RunQ(FileNamesInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    WCHAR first[32] = {0};
    memcpy(first, name->FileName, name->FileNameLength);
    ULONG index = name->FileIndex;
    Check(first[0] != L'.' && index > 2);
    /* A restart begins with ".", and an index continues after its entry. */
    Check(RunQ(FileNamesInformation, SL_RESTART_SCAN | SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    CheckName(L".", name->FileName, name->FileNameLength);
    irp.Parameters.QueryDirectory.FileIndex = 2;
    Check(RunQ(FileNamesInformation, SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    CheckName(first, name->FileName, name->FileNameLength);
    Check(name->FileIndex == index);
    irp.Parameters.QueryDirectory.FileIndex = 0;
    /* A buffer that ends after the first record leaves ".." for the next call. */
    Handle();
    Check(RunQ(FileNamesInformation, 0, 16, NULL) == STATUS_SUCCESS && written == 14);
    CheckName(L".", name->FileName, name->FileNameLength);
    Check(RunQ(FileNamesInformation, 0, 16, NULL) == STATUS_SUCCESS && written == 16);
    CheckName(L"..", name->FileName, name->FileNameLength);

    /* An empty directory still has both entries, and only those. */
    fcb.Node.ino = 200;
    Handle();
    SkipDots(NULL);
    Check(RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_NO_MORE_FILES && !written);
    Handle();
    Check(RunQ(FileNamesInformation, 0, sizeof(output), &text) == STATUS_NO_SUCH_FILE && !written);
    Handle();
    Check(RunQ(FileNamesInformation, 0, sizeof(output), &missing) == STATUS_NO_SUCH_FILE && !written);
    Handle();
    F2DropNames(&volume);
    F2DropInodes(&volume);
    Check(allocations == 0);
    TestLinks = FALSE;
    memset(&volume.Fs.root, 0, sizeof(volume.Fs.root));
    memset(&fcb.Node, 0, sizeof(fcb.Node));
    fcb.Node.kind = F2_DIR;
    puts("PASS dot entries, empty directories, restart, index and short buffers.");
}

static void Directory(void)
{
    const WCHAR *expected[] = {L"a.txt", L"bad\xF03A" L"ads", L"\uD55C\uAE00.txt", L"e\xD83D\xDE42.txt", L"last.bin"};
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
        Check(ino == 10 + i && row->ShortNameLength == 0 &&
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

static FILE_FS_SECTOR_SIZE_INFORMATION reported;
static NTSTATUS sectorStatus;
static ULONG sectorCalls;

NTSTATUS FsRtlGetSectorSizeInformation(PDEVICE_OBJECT target, PFILE_FS_SECTOR_SIZE_INFORMATION info)
{
    Check(target == &disk);
    ++sectorCalls;
    *info = reported;
    return sectorStatus;
}

static void Sectors(void)
{
    static const struct { USHORT logical; ULONG physical; } formats[] = {
        {512, 512}, {512, 4096}, {4096, 4096}
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(formats); ++i) {
        ULONG logical = formats[i].logical;
        ULONG physical = formats[i].physical;
        disk.SectorSize = formats[i].logical;
        reported.LogicalBytesPerSector = logical;
        reported.PhysicalBytesPerSectorForAtomicity = physical;
        reported.PhysicalBytesPerSectorForPerformance = physical;
        reported.FileSystemEffectivePhysicalBytesPerSectorForAtomicity = MAXULONG;
        reported.Flags = SSINFO_FLAGS_ALIGNED_DEVICE | SSINFO_FLAGS_PARTITION_ALIGNED_ON_DEVICE;
        Check(F2GetSectors(&disk, &volume.Sectors) == STATUS_SUCCESS);
        ULONG calls = sectorCalls;
        for (ULONG block = F2_BLOCK; block <= F2_MAX_BLOCK; block *= 4) {
            volume.Fs.block_size = block;
            volume.Fs.bytes = 256u << 20;
            volume.Fs.cp = 512;
            volume.Fs.free_blocks = 4215;
            FILE_FS_SECTOR_SIZE_INFORMATION info;
            Check(F2QueryVolume(&volume, FileFsSectorSizeInformation, &info, sizeof(info) - 1,
                                &written) == STATUS_INFO_LENGTH_MISMATCH && !written);
            Check(F2QueryVolume(&volume, FileFsSectorSizeInformation, &info, sizeof(info),
                                &written) == STATUS_SUCCESS && written == sizeof(info));
            Check(info.LogicalBytesPerSector == logical && info.PhysicalBytesPerSectorForAtomicity == physical &&
                  info.PhysicalBytesPerSectorForPerformance == physical &&
                  info.FileSystemEffectivePhysicalBytesPerSectorForAtomicity == physical &&
                  info.Flags == reported.Flags && !info.ByteOffsetForSectorAlignment &&
                  !info.ByteOffsetForPartitionAlignment);
            FILE_FS_SIZE_INFORMATION size;
            FILE_FS_FULL_SIZE_INFORMATION full;
            FILE_FS_FULL_SIZE_INFORMATION_EX ex;
            Check(F2QueryVolume(&volume, FileFsSizeInformation, &size, sizeof(size), &written) == STATUS_SUCCESS);
            Check(F2QueryVolume(&volume, FileFsFullSizeInformation, &full, sizeof(full), &written) == STATUS_SUCCESS);
            Check(F2QueryVolume(&volume, FileFsFullSizeInformationEx, &ex, sizeof(ex), &written) == STATUS_SUCCESS);
            Check(size.BytesPerSector == logical && full.BytesPerSector == logical && ex.BytesPerSector == logical);
            Check(size.SectorsPerAllocationUnit * logical == block && full.SectorsPerAllocationUnit * logical == block &&
                  ex.SectorsPerAllocationUnit * logical == block);
            ULONGLONG units = volume.Fs.bytes / block - 512;
            Check((ULONGLONG)size.TotalAllocationUnits.QuadPart == units && size.AvailableAllocationUnits.QuadPart == 4215 &&
                  (ULONGLONG)full.TotalAllocationUnits.QuadPart == units &&
                  full.CallerAvailableAllocationUnits.QuadPart == 4215 && full.ActualAvailableAllocationUnits.QuadPart == 4215);
            Check(ex.ActualTotalAllocationUnits == units && ex.CallerTotalAllocationUnits == units &&
                  ex.ActualAvailableAllocationUnits == 4215 && ex.CallerAvailableAllocationUnits == 4215 &&
                  ex.UsedAllocationUnits == units - 4215 && ex.AvailableCommittedAllocationUnits == 4215 &&
                  !ex.TotalReservedAllocationUnits && !ex.PoolAvailableAllocationUnits);
            volume.Fs.cp = 0;
            volume.Fs.free_blocks = 0;
            Check(sectorCalls == calls);
        }
    }
    /* An unavailable query and a failed device read are different cases. */
    FILE_FS_SECTOR_SIZE_INFORMATION info;
    sectorStatus = STATUS_NOT_SUPPORTED;
    Check(F2GetSectors(&disk, &info) == STATUS_SUCCESS && info.LogicalBytesPerSector == 4096 &&
          !info.Flags && info.ByteOffsetForSectorAlignment == SSINFO_OFFSET_UNKNOWN &&
          info.ByteOffsetForPartitionAlignment == SSINFO_OFFSET_UNKNOWN);
    disk.SectorSize = 0;
    Check(F2GetSectors(&disk, &info) == STATUS_SUCCESS && info.LogicalBytesPerSector == 512);
    sectorStatus = STATUS_IO_DEVICE_ERROR;
    Check(F2GetSectors(&disk, &info) == sectorStatus && info.LogicalBytesPerSector == 512);
    sectorStatus = STATUS_SUCCESS;
    reported.PhysicalBytesPerSectorForPerformance = 8192;
    reported.Flags = SSINFO_FLAGS_NO_SEEK_PENALTY;
    reported.ByteOffsetForSectorAlignment = SSINFO_OFFSET_UNKNOWN;
    reported.ByteOffsetForPartitionAlignment = 4096;
    Check(F2GetSectors(&disk, &info) == STATUS_SUCCESS && info.LogicalBytesPerSector == 4096 &&
          info.PhysicalBytesPerSectorForPerformance == 8192 && info.PhysicalBytesPerSectorForAtomicity == 4096 &&
          info.Flags == reported.Flags && info.ByteOffsetForSectorAlignment == SSINFO_OFFSET_UNKNOWN &&
          info.ByteOffsetForPartitionAlignment == 4096);
    /* A default sector size on the target object must not veto 4Kn. */
    disk.SectorSize = 512;
    Check(F2GetSectors(&disk, &info) == STATUS_SUCCESS && info.LogicalBytesPerSector == 4096);
    reported.PhysicalBytesPerSectorForAtomicity = 8192;
    Check(F2GetSectors(&disk, &info) == STATUS_SUCCESS && info.PhysicalBytesPerSectorForAtomicity == 8192 &&
          info.FileSystemEffectivePhysicalBytesPerSectorForAtomicity == F2_BLOCK);
    disk.SectorSize = 0;
    reported.LogicalBytesPerSector = 8192;
    Check(F2GetSectors(&disk, &info) == STATUS_BAD_DEVICE_TYPE);
    reported.LogicalBytesPerSector = 4096;
    reported.PhysicalBytesPerSectorForAtomicity = 512;
    Check(F2GetSectors(&disk, &info) == STATUS_BAD_DEVICE_TYPE);
    reported.PhysicalBytesPerSectorForAtomicity = 4096;
    reported.PhysicalBytesPerSectorForPerformance = 6144;
    Check(F2GetSectors(&disk, &info) == STATUS_BAD_DEVICE_TYPE);
    sectorStatus = STATUS_INVALID_DEVICE_REQUEST;
    disk.SectorSize = 768;
    Check(F2GetSectors(&disk, &info) == STATUS_BAD_DEVICE_TYPE);
    disk.SectorSize = 4096;
    puts("PASS 512n/512e/4Kn across 4/16 KiB units, sector metadata, unsupported queries and device errors.");
}

static void LinuxStat(void)
{
    FILE_STAT_LX_INFORMATION *lx = (PFILE_STAT_LX_INFORMATION)output;
    FILE_STAT_INFORMATION stat;
    fcb.Node.mode = 0106751;
    fcb.Node.uid = 0x80000001;
    fcb.Node.gid = 0xfeed1234;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatInformation, &stat, sizeof(stat), &written)
          == STATUS_SUCCESS && written == sizeof(stat));
    memset(output, 0xa5, sizeof(output));
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatLxInformation, output, sizeof(*lx) - 1, &written)
          == STATUS_INFO_LENGTH_MISMATCH && !written && output[0] == 0xa5);
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatLxInformation, output, sizeof(*lx), &written)
          == STATUS_SUCCESS && written == sizeof(*lx) && output[sizeof(*lx)] == 0xa5);
    Check(!memcmp(lx, &stat, sizeof(stat)) && lx->LxFlags == 7 && lx->LxUid == 0x80000001 &&
          lx->LxGid == 0xfeed1234 && lx->LxMode == 0106751 && !lx->LxDeviceIdMajor && !lx->LxDeviceIdMinor);
    fcb.Node.kind = F2_DIR;
    fcb.Node.mode = 0041755;
    for (UCHAR fold = 0; fold < 2; ++fold) {
        fcb.Node.casefold = fold;
        Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatLxInformation, output, sizeof(*lx), &written)
              == STATUS_SUCCESS && lx->LxFlags == (fold ? 7u : 23u) && lx->LxMode == 0041755);
    }
    fcb.Node.casefold = 0;
    fcb.Node.kind = F2_SYMLINK;
    fcb.Node.mode = 0120777;
    ccb.LinkDirectory = TRUE;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatLxInformation, output, sizeof(*lx), &written)
          == STATUS_SUCCESS && lx->LxFlags == 7 && lx->LxMode == 0120777 &&
          lx->ReparseTag == IO_REPARSE_TAG_SYMLINK);
    ccb.LinkDirectory = FALSE;
    ccb.Volume = TRUE;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatLxInformation, output, sizeof(*lx), &written)
          == STATUS_SUCCESS && !lx->LxFlags && !lx->LxMode && !lx->LxUid && !lx->LxGid);
    ccb.Volume = FALSE;
    fcb.Node.kind = F2_FILE;
    fcb.Node.mode = 0100644;
    puts("PASS Linux stat prefix, unsigned IDs, mode, casefold, symbolic link and volume handles.");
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
    fcb.Node.mtime = 17000000001234567LL;
    fcb.Node.birth = -116444736000000000LL;
    fcb.Node.atime = -1;
    fcb.Node.ctime = 2534023007999999999LL;
    disk.AlignmentRequirement = 511;
    file.CurrentByteOffset.QuadPart = 99000;
    file.Flags = FO_SYNCHRONOUS_IO;
    volume.Fs.serial = 323432;
    volume.Fs.bytes = 128 * 1024 * 1024;
    volume.Fs.block_size = 4096;

    Check(F2QueryFile(&volume, &request, &ccb, &file, FileAllInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    CheckName(path.Buffer, all->NameInformation.FileName, all->NameInformation.FileNameLength);
    Check(all->InternalInformation.IndexNumber.QuadPart == 57 &&
          all->BasicInformation.FileAttributes == FILE_ATTRIBUTE_READONLY &&
          all->BasicInformation.CreationTime.QuadPart == 0 &&
          all->BasicInformation.LastAccessTime.QuadPart == 116444735999999999LL &&
          all->BasicInformation.LastWriteTime.QuadPart == 133444736001234567LL &&
          all->BasicInformation.ChangeTime.QuadPart == 2650467743999999999LL &&
          all->StandardInformation.EndOfFile.QuadPart == (LONGLONG)fcb.Node.size &&
          all->StandardInformation.NumberOfLinks == 2 &&
          all->AlignmentInformation.AlignmentRequirement == 511 &&
          all->AccessInformation.AccessFlags == ccb.Access &&
          all->PositionInformation.CurrentByteOffset.QuadPart == 99000 &&
          all->ModeInformation.Mode == FILE_SYNCHRONOUS_IO_NONALERT);
    FILE_STREAM_INFORMATION *stream = (FILE_STREAM_INFORMATION *)output;
    limit = FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName);
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStreamInformation, output, limit - 1, &written)
          == STATUS_INFO_LENGTH_MISMATCH && !written);
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStreamInformation, output, limit + 3, &written)
          == STATUS_BUFFER_OVERFLOW && written == limit + sizeof(WCHAR));
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStreamInformation, output, sizeof(output), &written)
          == STATUS_SUCCESS && !stream->NextEntryOffset && written == limit + stream->StreamNameLength);
    CheckName(L"::$DATA", stream->StreamName, stream->StreamNameLength);
    Check(stream->StreamSize.QuadPart == (LONGLONG)fcb.Node.size &&
          stream->StreamAllocationSize.QuadPart == (LONGLONG)fcb.Node.size - 100 + 4096);
    fcb.Node.kind = F2_DIR;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStreamInformation, output, sizeof(output), &written)
          == STATUS_SUCCESS && !written);
    fcb.Node.kind = F2_SYMLINK;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStreamInformation, output, sizeof(output), &written)
          == STATUS_SUCCESS && !written);
    fcb.Node.kind = F2_FILE;
    limit = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName) + 6;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileAllInformation, output, limit, &written) == STATUS_BUFFER_OVERFLOW);
    Check(written == limit - 2 && all->NameInformation.FileNameLength == path.Length); /* no split surrogate */

    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStatBasicInformation, output, sizeof(output), &written) ==
          STATUS_SUCCESS);
    PFILE_STAT_BASIC_INFORMATION basic = (PFILE_STAT_BASIC_INFORMATION)output;
    ULONG ino;
    memcpy(&ino, &basic->FileId128, sizeof(ino));
    Check(ino == 57 && basic->FileId.QuadPart == 57 && basic->VolumeSerialNumber.QuadPart == 323432);
    Check(basic->LastWriteTime.QuadPart == 133444736001234567LL);
    LinuxStat();
    volume.Fs.root.birth = 1234567;
    Check(F2QueryVolume(&volume, FileFsVolumeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(((PFILE_FS_VOLUME_INFORMATION)output)->VolumeCreationTime.QuadPart == 116444736001234567LL);
    puts("PASS 100 ns file, directory, stat and volume times from 1601 through 9999.");
    fcb.Node.sparse = 1;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileAttributeTagInformation, output, sizeof(output), &written) ==
          STATUS_SUCCESS);
    Check(((PFILE_ATTRIBUTE_TAG_INFORMATION)output)->FileAttributes ==
          (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SPARSE_FILE));
    fcb.Node.sparse = 0;

    Check(F2QueryVolume(&volume, FileFsAttributeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    CheckName(L"F2FS", fs->FileSystemName, fs->FileSystemNameLength);
    ULONG required = FILE_READ_ONLY_VOLUME | FILE_CASE_SENSITIVE_SEARCH | FILE_SUPPORTS_OPEN_BY_FILE_ID |
                     FILE_SUPPORTS_HARD_LINKS | FILE_SUPPORTS_REPARSE_POINTS | FILE_SUPPORTS_EXTENDED_ATTRIBUTES |
                     FILE_SUPPORTS_SPARSE_FILES;
    Check((fs->FileSystemAttributes & required) == required);
    Check((fs->FileSystemAttributes & FILE_PERSISTENT_ACLS) == 0);

    disk.SectorSize = 4096;
    Check(F2QueryVolume(&volume, FileFsSizeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    PFILE_FS_SIZE_INFORMATION size = (PFILE_FS_SIZE_INFORMATION)output;
    Check(size->BytesPerSector == 4096 && size->SectorsPerAllocationUnit == 1 &&
          size->AvailableAllocationUnits.QuadPart == 0 && size->TotalAllocationUnits.QuadPart == 32768);
    volume.Fs.block_size = 16384;
    Check(F2QueryVolume(&volume, FileFsSizeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(size->BytesPerSector == 4096 && size->SectorsPerAllocationUnit == 4 &&
          size->TotalAllocationUnits.QuadPart == 8192);
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStandardInformation, output, sizeof(output), &written) ==
          STATUS_SUCCESS);
    Check(((PFILE_STANDARD_INFORMATION)output)->AllocationSize.QuadPart ==
          (LONGLONG)fcb.Node.size - 100 + 16384);
    volume.Fs.block_size = 4096;
}

static ULONG AttributesOf(uint8_t kind, uint16_t mode)
{
    fcb.Node.kind = kind;
    fcb.Node.mode = mode;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileBasicInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    return ((PFILE_BASIC_INFORMATION)output)->FileAttributes;
}

static void WritableVolume(void)
{
    const F2_FCB saved = fcb;
    uint64_t room = 1234;
    volume.Fs.free_blocks = 4215;
    Check(AttributesOf(F2_FILE, 0644) == FILE_ATTRIBUTE_READONLY);
    volume.Writable = TRUE;
    volume.Writer = (F2_WRITER *)&room;
    Check(AttributesOf(F2_FILE, 0644) == FILE_ATTRIBUTE_NORMAL && AttributesOf(F2_FILE, 0444) == FILE_ATTRIBUTE_READONLY);
    Check(AttributesOf(F2_DIR, 0555) == FILE_ATTRIBUTE_DIRECTORY && AttributesOf(F2_SYMLINK, 0777) == FILE_ATTRIBUTE_REPARSE_POINT);
    fcb = saved;
    fcb.DeletePending = TRUE;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileStandardInformation, output, sizeof(output), &written) ==
          STATUS_SUCCESS && ((PFILE_STANDARD_INFORMATION)output)->DeletePending);
    fcb = saved;
    Check(F2QueryVolume(&volume, FileFsAttributeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    ULONG flags = ((PFILE_FS_ATTRIBUTE_INFORMATION)output)->FileSystemAttributes;
    Check(!FlagOn(flags, FILE_READ_ONLY_VOLUME) && FlagOn(flags, FILE_SUPPORTS_EXTENDED_ATTRIBUTES) &&
          FlagOn(flags, FILE_SUPPORTS_SPARSE_FILES));
    Check(F2QueryVolume(&volume, FileFsDeviceInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(!FlagOn(((PFILE_FS_DEVICE_INFORMATION)output)->Characteristics, FILE_READ_ONLY_DEVICE));
    PFILE_FS_SIZE_INFORMATION size = (PFILE_FS_SIZE_INFORMATION)output;
    Check(F2QueryVolume(&volume, FileFsSizeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(size->AvailableAllocationUnits.QuadPart == 1234);
    /* After a failed write only the checkpoint counts. */
    volume.Writer = NULL;
    Check(F2QueryVolume(&volume, FileFsSizeInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(size->AvailableAllocationUnits.QuadPart == 4215);
    volume.Writable = FALSE;
    volume.Fs.free_blocks = 0;
    puts("PASS attributes, flags and free space of a writable volume.");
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
    return F2Resolve(&volume, &request, &stack, link, node);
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
    Check(F2QueryFile(&volume, &request, &resolved, &file, FileAttributeTagInformation, output, sizeof(output),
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

static void HardLinks(void)
{
    F2_FCB target = {0};
    F2_CCB link = {0};
    link.Fcb = &target;
    Check(f2_inode(&volume.Fs, LINK_DATA, &target.Node) == F2_OK);
    PFILE_LINKS_INFORMATION info = (PFILE_LINKS_INFORMATION)output;
    for (ULONG size = 1; size <= 129; ++size) {
        memset(output, 0xAA, sizeof(output));
        NTSTATUS status = F2QueryFile(&volume, &request, &link, &file, FileHardLinkInformation, output, size, &written);
        if (size < 8) {
            Check(status == STATUS_INFO_LENGTH_MISMATCH && !written);
            continue;
        }
        ULONG count = (size - 8) / 40;
        Check(status == (size < 128 ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS));
        Check(info->BytesNeeded == 128 && info->EntriesReturned == count && written == 8 + 40 * count);
        for (ULONG i = 0; i < count; ++i) {
            PFILE_LINK_ENTRY_INFORMATION row = (PFILE_LINK_ENTRY_INFORMATION)(output + 8 + 40 * i);
            Check(row->ParentFileId == (i == 2 ? LINK_SUB : LINK_ROOT));
            Check(row->NextEntryOffset == (i + 1 == count ? 0u : 40u));
            CheckName(i == 0 ? L"Data.bin" : i == 1 ? L"Alias.bin" : L"Hard.bin",
                      row->FileName, row->FileNameLength * sizeof(WCHAR));
            Check(!output[8 + 40 * i + 4] && !output[8 + 40 * i + 39]);
        }
        Check(output[written] == 0xAA);
    }
    Check(F2QueryFile(&volume, &request, &link, &file, FileHardLinkFullIdInformation, output, 136, &written) == STATUS_SUCCESS);
    Check(info->BytesNeeded == 136 && info->EntriesReturned == 3 && written == 136);
    PFILE_LINK_ENTRY_FULL_ID_INFORMATION last = (PFILE_LINK_ENTRY_FULL_ID_INFORMATION)(output + 96);
    ULONG id[4] = {LINK_SUB};
    Check(!memcmp(id, &last->ParentFileId, sizeof(id)) && !last->NextEntryOffset);
    CheckName(L"Hard.bin", last->FileName, last->FileNameLength * sizeof(WCHAR));
    target.Node.links++;
    Check(F2QueryFile(&volume, &request, &link, &file, FileHardLinkInformation, output, 128, &written) ==
          STATUS_FILE_CORRUPT_ERROR && !written);
    Check(f2_inode(&volume.Fs, FOLD_STREET, &target.Node) == F2_OK);
    Check(F2QueryFile(&volume, &request, &link, &file, FileHardLinkInformation, output, 128, &written) == STATUS_SUCCESS);
    Check(info->EntriesReturned == 1 && info->Entry.ParentFileId == FOLD_DIR);
    CheckName(L"Stra\u00DFe.txt", info->Entry.FileName, info->Entry.FileNameLength * sizeof(WCHAR));
    FILE_OBJECT object = {0};
    IO_STACK_LOCATION stack = {0};
    F2_CCB resolved = {0};
    F2_NODE node;
    stack.FileObject = &object;
    stack.Parameters.Create.Options = FILE_OPEN_BY_FILE_ID;
    object.FileName.Buffer = (PWCHAR)id;
    object.FileName.Length = object.FileName.MaximumLength = sizeof(id);
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_SUCCESS && node.ino == LINK_SUB);
    CheckName(L"\\Sub", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    RtlZeroMemory(&resolved, sizeof(resolved));
    id[3] = 1;
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_INVALID_PARAMETER);
    object.FileName.Length = 8;
    id[0] = LINK_ROOT;
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_SUCCESS && node.ino == LINK_ROOT);
    CheckName(L"\\", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    RtlZeroMemory(&resolved, sizeof(resolved));
    id[0] = LINK_CHILD;
    /* The index, its first page, the directory map and the path. */
    for (ULONG i = 1; i <= 4; ++i) {
        F2DropLinkIndex(&volume);
        failAllocation = i;
        NTSTATUS status = F2Resolve(&volume, &request, &stack, &resolved, &node);
        Check(!failAllocation);
        if (i == 2) {
            /* The request went on alone and left an empty, usable index. */
            Check(status == STATUS_SUCCESS && node.ino == LINK_CHILD && volume.LinkIndex);
            ReleasePath(&resolved);
            RtlZeroMemory(&resolved, sizeof(resolved));
        } else Check(status == STATUS_INSUFFICIENT_RESOURCES && !volume.LinkIndex);
    }
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_SUCCESS && node.ino == LINK_CHILD);
    CheckName(L"\\Sub\\Nested\\Child", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    RtlZeroMemory(&resolved, sizeof(resolved));
    id[0] = 20;
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_NOT_SUPPORTED);
    id[0] = 10000;
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_OBJECT_NAME_NOT_FOUND);
    object.FileName.Length = 6;
    Check(F2Resolve(&volume, &request, &stack, &resolved, &node) == STATUS_INVALID_PARAMETER);
    F2DropLinkIndex(&volume);
    puts("PASS hard link records, parent IDs, short buffers, Unicode, open by ID and allocation failures.");
}

static UCHAR baseline[128];

static NTSTATUS OpenIno(ULONG ino)
{
    ULONG id[2] = {ino};
    UNICODE_STRING binary = {sizeof(id), sizeof(id), (PWCHAR)id};
    F2_CCB handle = {0};
    F2_NODE node;
    NTSTATUS status = F2OpenId(&volume, &request, &binary, &handle, &node);
    if (status == STATUS_SUCCESS) {
        Check(node.ino == ino);
        ReleasePath(&handle);
    } else Check(!handle.Name.Buffer);
    return status;
}

static NTSTATUS Links(ULONG ino, ULONG count, PUCHAR buffer)
{
    F2_FCB target = {0};
    F2_CCB handle = {0};
    handle.Fcb = &target;
    Check(f2_inode(&volume.Fs, ino, &target.Node) == F2_OK);
    target.Node.links = count;
    memset(buffer, 0xAA, sizeof(baseline));
    return F2QueryLinks(&volume, &request, &handle, FALSE, buffer, sizeof(baseline), &written);
}

/* Look for something else, walk to the end, or replace the index. */
static void OtherLinks(void)
{
    UCHAR found[sizeof(baseline)];
    Check(Links(LINK_DATA, 3, found) == STATUS_SUCCESS && !memcmp(found, baseline, sizeof(found)));
}
static void OtherMiss(void) { Check(OpenIno(10000) == STATUS_OBJECT_NAME_NOT_FOUND); }
static void OtherFailure(void)
{
    failNext = 1;
    NTSTATUS status = OpenIno(10000);
    Check(failNext ? status == STATUS_OBJECT_NAME_NOT_FOUND : status == STATUS_IO_DEVICE_ERROR);
    failNext = 0;
}
static void OtherVerify(void) { F2DropLinkIndex(&volume); }
static void OtherRestart(void)
{
    F2DropLinkIndex(&volume);
    OtherLinks();
}

static void SharedWalks(void)
{
    void (*const others[])(void) = {NULL, OtherLinks, OtherMiss, OtherFailure, OtherVerify, OtherRestart};
    UCHAR found[sizeof(baseline)];
    ULONG calls = nextCalls;
    Check(Links(LINK_DATA, 3, baseline) == STATUS_SUCCESS && written == sizeof(baseline));
    Check(OpenIno(10000) == STATUS_OBJECT_NAME_NOT_FOUND);
    ULONG whole = nextCalls - calls;
    F2DropLinkIndex(&volume);

    /* One step per request. Cancellation must neither lose nor repeat one. */
    calls = nextCalls;
    ULONG cancelled = 0;
    for (;;) {
        cancelAt = 2;
        NTSTATUS status = OpenIno(10000);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND) break;
        Check(status == STATUS_CANCELLED && volume.LinkIndex && nextCalls == calls + ++cancelled);
    }
    Check(cancelled == whole - 1 && nextCalls == calls + whole);
    cancelAt = 0;
    Check(Links(LINK_DATA, 3, found) == STATUS_SUCCESS && !memcmp(found, baseline, sizeof(found)));
    Check(nextCalls == calls + whole);

    for (ULONG i = 0; i < RTL_NUMBER_OF(others); ++i) {
        for (ULONG query = 0; query < 3; ++query) {
            for (ULONG at = 1;; ++at) {
                F2DropLinkIndex(&volume);
                yieldAt = at;
                meanwhile = others[i];
                if (query == 0)
                    Check(Links(LINK_DATA, 3, found) == STATUS_SUCCESS && !memcmp(found, baseline, sizeof(found)));
                else
                    Check(OpenIno(query == 1 ? LINK_CHILD : 10000) ==
                          (query == 1 ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND));
                if (yieldAt) break;
            }
            Check(query != 2 || yieldAt == 1);
            yieldAt = 0;
        }
    }
    F2DropLinkIndex(&volume);
    Check(!allocations);

    /* The volume went away while Gate was free. */
    yieldAt = 5;
    meanwhile = OtherVerify;
    yieldStatus = STATUS_VOLUME_DISMOUNTED;
    Check(OpenIno(10000) == STATUS_VOLUME_DISMOUNTED && !volume.LinkIndex && !allocations);
    yieldStatus = STATUS_SUCCESS;
    meanwhile = NULL;

    ladder = TRUE;
    calls = nextCalls;
    Check(OpenIno(LADDER_BASE + LADDER) == STATUS_OBJECT_NAME_NOT_FOUND && nextCalls - calls <= 3 * (LADDER + 1));
    Check(OpenIno(LADDER_BASE + LADDER - 1) == STATUS_SUCCESS);
    Check(Links(LADDER_BASE + 50, 2, found) == STATUS_SUCCESS);
    Check(((PFILE_LINKS_INFORMATION)found)->Entry.ParentFileId == LADDER_BASE + 49);
    ladder = FALSE;
    F2DropLinkIndex(&volume);
    Check(!allocations);
    puts("PASS cancelled walks resume, concurrent requests share one index, repeated directories end.");
}

/* More names than the index can hold, including a directory in every inode
 * range, so that a private walk has to copy the map. */
static void LargeWalks(void)
{
    UCHAR found[sizeof(baseline)];
    const ULONG count = 1000000, last = 1000 + count - 1;
    syntheticCount = count;
    syntheticDirs = 5000;
    ULONG whole = count + count / syntheticDirs + 1;
    ULONG calls = nextCalls;
    Check(OpenIno(last) == STATUS_SUCCESS && volume.LinkIndex);
    Check(nextCalls - calls <= whole);
    SIZE_T kept = allocations;
    calls = nextCalls;
    Check(OpenIno(last + 1) == STATUS_OBJECT_NAME_NOT_FOUND && allocations == kept);
    ULONG tail = nextCalls - calls;
    Check(tail > 150000 && tail < 170000);

    calls = nextCalls;
    Check(OpenIno(1000) == STATUS_SUCCESS && OpenIno(800000) == STATUS_SUCCESS && nextCalls == calls);
    Check(Links(800001, 1, found) == STATUS_SUCCESS && nextCalls == calls);
    Check(Links(last, 1, found) == STATUS_SUCCESS && written == 48 && allocations == kept);
    Check(((PFILE_LINKS_INFORMATION)found)->Entry.ParentFileId == LINK_ROOT);
    CheckName(L"n01000999", ((PFILE_LINKS_INFORMATION)found)->Entry.FileName, 18);

    /* A plain release costs nothing. A verification starts over. */
    calls = nextCalls;
    yieldAt = 50000;
    Check(OpenIno(last + 1) == STATUS_OBJECT_NAME_NOT_FOUND && !yieldAt && nextCalls - calls == tail);
    calls = nextCalls;
    yieldAt = 50000;
    meanwhile = OtherVerify;
    Check(OpenIno(last + 1) == STATUS_OBJECT_NAME_NOT_FOUND && nextCalls - calls == whole + 49999);
    meanwhile = NULL;
    Check(allocations == kept);

    calls = nextCalls;
    cancelAt = 50000;
    Check(OpenIno(last) == STATUS_CANCELLED && nextCalls - calls == 49999);
    failNext = 50000;
    Check(OpenIno(last) == STATUS_IO_DEVICE_ERROR);
    ULONG ranges = 0;
    for (;; ++ranges) {
        failAllocation = ranges + 1;
        NTSTATUS status = OpenIno(last + 1);
        if (failAllocation) break;
        Check(status == STATUS_INSUFFICIENT_RESOURCES && allocations == kept);
    }
    failAllocation = 0;
    Check(ranges > 30 && allocations == kept && volume.LinkIndex); /* walk, copied map, new map */
    calls = nextCalls;
    Check(OpenIno(800000) == STATUS_SUCCESS && nextCalls == calls);
    F2DropLinkIndex(&volume);

    /* The 32-bit size of the answer must not wrap. */
    syntheticDirs = 0;
    syntheticIno = 500;
    syntheticCount = MAXULONG;
    F2_FCB target = {0};
    F2_CCB handle = {0};
    handle.Fcb = &target;
    target.Node.ino = syntheticIno;
    target.Node.kind = F2_FILE;
    target.Node.links = MAXULONG;
    calls = nextCalls;
    Check(F2QueryLinks(&volume, &request, &handle, FALSE, found, sizeof(found), &written) == STATUS_NOT_SUPPORTED);
    Check(nextCalls - calls == (MAXULONG - 8) / 536 + 1);
    F2DropLinkIndex(&volume);
    syntheticIno = syntheticCount = 0;
    Check(!allocations);
    puts("PASS walks past the index budget, their cancellation, failures, restart and size overflow.");
}

static void Indexes(void)
{
    F2_NODE node;
    F2_FCB target = {0};
    F2_CCB link = {0};
    link.Fcb = &target;
    F2_CCB resolved = {0};
    ULONG id[2] = {LINK_SUB};
    UNICODE_STRING binary = {sizeof(id), sizeof(id), (PWCHAR)id};
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS && node.ino == LINK_SUB);
    ReleasePath(&resolved);
    Check(f2_inode(&volume.Fs, LINK_DATA, &node) == F2_OK);
    target.Node = node;
    Check(F2QueryLinks(&volume, &request, &link, FALSE, output, 128, &written) == STATUS_SUCCESS && written == 128);
    ULONG calls = nextCalls;
    Check(F2QueryLinks(&volume, &request, &link, FALSE, output, 128, &written) == STATUS_SUCCESS && nextCalls == calls);
    id[0] = LINK_DATA;
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS && nextCalls == calls);
    CheckName(L"\\Data.bin", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    id[0] = LINK_CHILD;
    failNext = 1;
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_IO_DEVICE_ERROR && !volume.LinkIndex);
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS);
    ReleasePath(&resolved);
    F2DropLinkIndex(&volume);

    syntheticCount = 70000;
    id[0] = 70999;
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS && node.ino == id[0]);
    CheckName(L"\\n00070999", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    calls = nextCalls;
    id[0] -= 4096;
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS && nextCalls == calls);
    CheckName(L"\\n00066903", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    target.Node = node;
    Check(F2QueryLinks(&volume, &request, &link, FALSE, output, 128, &written) == STATUS_SUCCESS && nextCalls == calls);
    F2DropLinkIndex(&volume);
    syntheticCount = 0;
    Check(!allocations);

    volume.Fs.root.size = 40960;
    probeResult = F2_OK;
    calls = nextCalls;
    CheckPath(L"\\Data.bin", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    Check(nextCalls == calls && probeCalls);
    probeResult = F2_IO;
    CheckPathError(L"\\Data.bin", 0, STATUS_IO_DEVICE_ERROR);
    probeResult = F2_END;
    failNext = 3;
    CheckPathError(L"\\data.bin", 0, STATUS_IO_DEVICE_ERROR);
    Check(!volume.Names);
    failAllocation = 3; /* path allocation, name buckets, first page */
    CheckPath(L"\\data.bin", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    Check(!volume.Names);
    Check(ResolvePath(L"\\data.bin", NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS && volume.Names);
    ReleasePath(&resolved);
    calls = nextCalls;
    Check(ResolvePath(L"\\ALIAS.BIN", NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS && nextCalls == calls);
    CheckName(L"\\Alias.bin", resolved.Name.Buffer, resolved.Name.Length);
    ReleasePath(&resolved);
    Check(ResolvePath(L"\\ALIAS.BIN", NULL, SL_CASE_SENSITIVE, 0, &resolved, &node) ==
          STATUS_OBJECT_NAME_NOT_FOUND && nextCalls == calls);
    ReleasePath(&resolved);
    F2DropNames(&volume);
    volume.Fs.root.size = 0;
    Check(!allocations);
    puts("PASS hash probes, Windows spelling index, 70,000 names, resumed ID scans, I/O retry and cache release.");
}

static void InlineListing(void)
{
    F2_NODE first, last;
    ULONG size;
    uint32_t done = 0;
    UCHAR bytes[2050];
    inlineBatch = failPayload = TRUE;
    syntheticCount = 2;
    Handle();
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(F2ChildInode(&volume, 1000, &first) == F2_OK && first.inline_data);
    Check(F2ChildInode(&volume, 1001, &last) == F2_OK && last.inline_data);
    Check(F2EaSize(&volume, &first, &size) == STATUS_SUCCESS && !size);
    Check(!F2TryInlineRead(&volume, &first, 0, bytes, 1, &done, 0, 0) && !done);
    memset(bytes, 0xAA, sizeof(bytes));
    Check(F2TryInlineRead(&volume, &last, 0, bytes, sizeof(bytes), &done, 0, 0));
    Check(done == 2048 && !memcmp(bytes, &last.ino, 4) && bytes[2047] == (UCHAR)last.ino &&
          bytes[2048] == 0xAA);
    Check(F2TryInlineRead(&volume, &last, 2047, bytes, MAXULONG, &done, 0, 0));
    Check(done == 1 && bytes[0] == (UCHAR)last.ino && bytes[1] == 3);
    Check(!F2TryInlineRead(&volume, &last, 2048, bytes, 1, &done, 0, 0));
    Check(!F2TryInlineRead(&volume, &last, 0, bytes, 0, &done, 0, 0));
    Check(!F2TryInlineRead(&volume, &last, 0, bytes, 1, &done, IRP_NOCACHE, 0));
    Check(!F2TryInlineRead(&volume, &last, 0, bytes, 1, &done, IRP_PAGING_IO, 0));
    Check(!F2TryInlineRead(&volume, &last, 0, bytes, 1, &done, 0, FO_NO_INTERMEDIATE_BUFFERING));
    F2_NODE changed = last;
    ++changed.block;
    Check(!F2EmptyEa(&volume, &changed) && !F2TryInlineRead(&volume, &changed, 0, bytes, 1, &done, 0, 0));
    changed = last;
    ++changed.size;
    Check(!F2TryInlineRead(&volume, &changed, 0, bytes, 1, &done, 0, 0));
    F2DropInodes(&volume);
    Check(!F2EmptyEa(&volume, &last) && !F2TryInlineRead(&volume, &last, 0, bytes, 1, &done, 0, 0));
    Check(!volume.InlinePage && !volume.InlineUsed);
    F2DropNames(&volume);

    /* A single-entry first query can precede a bulk continuation. Preserve
     * the first payload without reading any of its neighbors. */
    Handle();
    ULONG reads = inodeCalls;
    ULONG batches = batchCalls;
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, 512, NULL) == STATUS_SUCCESS);
    Check(ccb.Cursor == 1 && inodeCalls == reads + 1 && batchCalls == batches);
    Check(F2ChildInode(&volume, 1000, &first) == F2_OK && first.inline_data);
    Check(F2EmptyEa(&volume, &first) && F2TryInlineRead(&volume, &first, 0, bytes, 4, &done, 0, 0));
    Check(done == 4 && !memcmp(bytes, &first.ino, 4));
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(ccb.Cursor == 2 && batchCalls == batches + 1 && inodeCalls == reads + 1);
    Check(F2TryInlineRead(&volume, &first, 0, bytes, 4, &done, 0, 0));
    Check(done == 4 && !memcmp(bytes, &first.ino, 4));
    F2DropInodes(&volume);
    F2DropNames(&volume);

    /* Overwrite the first page while its metadata still exists. Also
     * exercise the single-page fallback after read-ahead throttles. */
    adjacent = FALSE;
    batchCalls = 0;
    syntheticCount = F2_INLINE_PAGES * (F2_INLINE_PAGE_BYTES / 2048) + 2;
    Handle();
    while (RunQ(FileDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS)
        Check(written);
    Check(ccb.Cursor == syntheticCount && volume.InlinePage == F2_INLINE_PAGES + 1 && batchCalls == 16);
    Check(F2EmptyEa(&volume, &first) && !F2TryInlineRead(&volume, &first, 0, bytes, 1, &done, 0, 0));
    Check(F2ChildInode(&volume, syntheticCount + 999, &last) == F2_OK);
    Check(F2TryInlineRead(&volume, &last, 0, bytes, 4, &done, 0, 0));
    Check(done == 4 && !memcmp(bytes, &last.ino, 4));
    /* Replace a cached row by a single read with a colliding inode. */
    syntheticCount += 32768;
    irp.Parameters.QueryDirectory.FileIndex = syntheticCount - 1;
    Check(RunQ(FileDirectoryInformation, SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY,
               sizeof(output), NULL) == STATUS_SUCCESS);
    Check(!F2EmptyEa(&volume, &last) && !F2TryInlineRead(&volume, &last, 0, bytes, 1, &done, 0, 0));
    F2DropInodes(&volume);
    F2DropNames(&volume);
    inlineBatch = FALSE;
    Check(!allocations);
    puts("PASS inline reads, short EOF, bypass, failed allocation, ring reuse, inode collision and release.");
}

static void DirectListing(void)
{
    F2_NODE node, changed;
    directBatch = TRUE;
    syntheticCount = 3;
    Handle();
    Check(RunQ(FileDirectoryInformation, SL_RETURN_SINGLE_ENTRY, 512, NULL) == STATUS_SUCCESS);
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    for (ULONG ino = 1000; ino < 1003; ++ino) {
        Check(F2ChildInode(&volume, ino, &node) == F2_OK);
        const F2_DIRECT *direct = F2ListedBlocks(&volume, &node, 0, 0);
        Check(direct && direct->block[0] == ino && direct->block[1] == ino + 1);
    }
    Check(!F2ListedBlocks(&volume, &node, IRP_PAGING_IO, 0));
    Check(!F2ListedBlocks(&volume, &node, IRP_NOCACHE, 0));
    Check(!F2ListedBlocks(&volume, &node, 0, FO_NO_INTERMEDIATE_BUFFERING));
    volume.Fs.recovery.count = 1;
    Check(!F2ListedBlocks(&volume, &node, 0, 0));
    volume.Fs.recovery.count = 0;
    volume.Fs.recovery.orphan_count = 1;
    Check(!F2ListedBlocks(&volume, &node, 0, 0));
    volume.Fs.recovery.orphan_count = 0;
    changed = node;
    ++changed.block;
    Check(!F2ListedBlocks(&volume, &changed, 0, 0));
    directBatch = FALSE;
    syntheticCount += 32768;
    irp.Parameters.QueryDirectory.FileIndex = syntheticCount - 1;
    Check(RunQ(FileDirectoryInformation, SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY,
               sizeof(output), NULL) == STATUS_SUCCESS);
    Check(!F2ListedBlocks(&volume, &node, 0, 0));
    Check(F2ChildInode(&volume, node.ino + 32768, &changed) == F2_OK);
    Check(!F2ListedBlocks(&volume, &changed, 0, 0));
    Check(F2ChildInode(&volume, 1000, &node) == F2_OK && F2ListedBlocks(&volume, &node, 0, 0));
    F2DropInodes(&volume);
    Check(!F2ListedBlocks(&volume, &node, 0, 0));
    F2DropNames(&volume);
    Check(!allocations);
    puts("PASS listed block addresses, bypass, inode identity, collision and invalidation.");
}

static void BatchedListing(void)
{
    UNICODE_STRING filtered = RTL_CONSTANT_STRING(L"n000010?1");
    UNICODE_STRING dense = RTL_CONSTANT_STRING(L"n000010*");
    UNICODE_STRING all = RTL_CONSTANT_STRING(L"*");
    volume.Fs.read_blocks = UnusedRead;
    syntheticCount = 100;
    Handle();
    Check(RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    Handle();
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), &filtered) == STATUS_SUCCESS);
    Handle();
    Check(RunQ(FileDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(RunQ(FileDirectoryInformation, 0, 256, NULL) == STATUS_SUCCESS && !batchCalls);
    F2DropInodes(&volume);
    Handle();
    batchError = F2_BATCH_IO;
    volume.Io.Status = STATUS_VERIFY_REQUIRED;
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), NULL) == STATUS_VERIFY_REQUIRED && !ccb.Cursor);
    volume.Io.Status = STATUS_IO_DEVICE_ERROR;
    batchError = F2_IO;
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), NULL) == STATUS_IO_DEVICE_ERROR && !ccb.Cursor);
    batchError = F2_BATCH_IO;
    failInode = 1;
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), NULL) == STATUS_IO_DEVICE_ERROR && !ccb.Cursor);
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS && ccb.Cursor > 16);
    Check(batchCalls == 3);
    F2DropInodes(&volume);
    Handle();
    batchError = 0;
    batchCalls = 0;
    Check(RunQ(FileDirectoryInformation, 0, sizeof(output), &all) == STATUS_SUCCESS);
    Check(batchCalls == 16 && ccb.Cursor > 16);
    F2DropInodes(&volume);
    Handle();
    adjacent = TRUE;
    batchCalls = 0;
    ULONG reads = inodeCalls;
    while (RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS)
        Check(written && ccb.Cursor <= syntheticCount);
    Check(ccb.Cursor == syntheticCount && batchCalls == 50 && inodeCalls == reads);
    F2DropInodes(&volume);
    Handle();
    batchCalls = 0;
    reads = inodeCalls;
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), &dense) == STATUS_SUCCESS);
    Check(inodeCalls == reads + 8 && batchCalls && ccb.ConsecutiveMatches == 8);
    ULONG after = batchCalls;
    Check(RunQ(FileFullDirectoryInformation, SL_NO_CURSOR_UPDATE, sizeof(output), &filtered) == STATUS_SUCCESS);
    Check(ccb.ConsecutiveMatches == 8 && batchCalls == after);
    while (RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS)
        Check(written && ccb.Cursor <= syntheticCount);
    Check(ccb.Cursor == syntheticCount && batchCalls == 46 && ccb.ConsecutiveMatches == 8);
    F2DropInodes(&volume);
    Check(RunQ(FileFullDirectoryInformation, SL_RESTART_SCAN, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(inodeCalls >= reads + 16 && ccb.ConsecutiveMatches == 8);
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(!ccb.ConsecutiveMatches);
    F2DropInodes(&volume);
    Handle();
    batchCalls = 0;
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), &filtered) == STATUS_SUCCESS);
    Check(!batchCalls && !ccb.ConsecutiveMatches);
    F2DropInodes(&volume);
    F2DropNames(&volume);
    InlineListing();
    DirectListing();
    Handle();
    volume.Fs.read_blocks = NULL;
    volume.Io.Status = STATUS_SUCCESS;
    Check(!allocations);
    puts("PASS directory read-ahead, filters, throttling, verify, failed batch and single-page retry.");
}

/* A corrupt inode keeps its name, ID and type hint. Listing continues. */
static void CorruptListing(void)
{
    static const FILE_INFORMATION_CLASS types[] = {
        FileDirectoryInformation, FileFullDirectoryInformation, FileIdBothDirectoryInformation
    };
    F2_NODE saved = volume.Fs.root, node;
    F2_CCB resolved;
    volume.Fs.root.size = 40960;
    fcb.Node = volume.Fs.root;
    syntheticCount = 600;
    corruptIno = 1300;
    for (ULONG pass = 0; pass < 2 * RTL_NUMBER_OF(types); ++pass) {
        FILE_INFORMATION_CLASS type = types[pass / 2];
        syntheticType = pass & 1 ? F2_DENTRY_DIRECTORY : F2_DENTRY_REGULAR;
        ULONG seen = 0;
        NTSTATUS status;
        F2DropInodes(&volume);
        Handle();
        while ((status = RunQ(type, 0, sizeof(output), NULL)) == STATUS_SUCCESS) {
            for (PUCHAR p = output;;) {
                PFILE_DIRECTORY_INFORMATION row = (PFILE_DIRECTORY_INFORMATION)p;
                WCHAR expected[16];
                ULONG ino = 1000 + seen++;
                swprintf_s(expected, RTL_NUMBER_OF(expected), L"n%08lu", ino);
                CheckName(expected, type == FileDirectoryInformation ? row->FileName :
                          type == FileFullDirectoryInformation ? ((PFILE_FULL_DIR_INFORMATION)p)->FileName :
                          ((PFILE_ID_BOTH_DIR_INFORMATION)p)->FileName, row->FileNameLength);
                Check(row->FileAttributes == (ULONG)(FILE_ATTRIBUTE_READONLY |
                      (ino == corruptIno && (pass & 1) ? FILE_ATTRIBUTE_DIRECTORY : 0)));
                if (type == FileIdBothDirectoryInformation)
                    Check(((PFILE_ID_BOTH_DIR_INFORMATION)p)->FileId.QuadPart == ino);
                if (type != FileDirectoryInformation)
                    Check(!((PFILE_FULL_DIR_INFORMATION)p)->EaSize);
                if (ino == corruptIno) Check(!row->EndOfFile.QuadPart && !row->AllocationSize.QuadPart);
                if (!row->NextEntryOffset) break;
                p += row->NextEntryOffset;
            }
        }
        Check(status == STATUS_NO_MORE_FILES && seen == syntheticCount);
    }
    /* The placeholder must not be cached as a valid inode. */
    Check(ResolvePath(L"\\n00001300", NULL, 0, 0, &resolved, &node) == STATUS_FILE_CORRUPT_ERROR);
    ReleasePath(&resolved);

    /* An I/O error before the same entry leaves the cursor for a retry. */
    F2DropInodes(&volume);
    Handle();
    irp.Parameters.QueryDirectory.FileIndex = corruptIno - 1000;
    failInode = 1;
    Check(RunQ(FileDirectoryInformation, SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY,
               sizeof(output), NULL) == STATUS_IO_DEVICE_ERROR && !written);
    Check(ccb.Cursor == corruptIno - 1000);
    Check(RunQ(FileDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(ccb.Cursor == corruptIno - 999);

    syntheticCount = corruptIno = 0;
    syntheticType = F2_DENTRY_REGULAR;
    volume.Fs.root = fcb.Node = saved;
    F2DropNames(&volume);
    F2DropInodes(&volume);
    Handle();
    Check(!allocations);
    puts("PASS listings past a corrupt inode, type hint, open failure and I/O retry.");
}

static ULONG randomState = 0xF2F52010;
static ULONG Random(ULONG limit)
{
    randomState ^= randomState << 13;
    randomState ^= randomState >> 17;
    randomState ^= randomState << 5;
    return (ULONG)((ULONGLONG)randomState * limit >> 32);
}

/* Many of these differ only in case. Windows cannot use some as they are. */
static ULONG RandomName(UCHAR *raw)
{
    static const char *const parts[] = {"a", "A", "b", "\xc3\xa9", "\xc3\x89", ":", " ", "\xff"};
    ULONG bytes = 0;
    for (ULONG i = 1 + Random(3); i; --i) {
        const char *part = parts[Random(RTL_NUMBER_OF(parts))];
        for (; *part; ++part) raw[bytes++] = (UCHAR)*part;
    }
    return bytes;
}

static ULONG ModelIndex(const UCHAR *raw, ULONG bytes)
{
    ULONG i = 0;
    while (i < modelCount && (model[i].Bytes != bytes || memcmp(model[i].Raw, raw, bytes))) ++i;
    return i;
}

static void Spell(const UCHAR *raw, ULONG bytes, PUNICODE_STRING name)
{
    F2_ENTRY entry = {0};
    entry.length = (USHORT)bytes;
    memcpy(entry.name, raw, bytes);
    Check(F2DecodeName(&entry, name) == STATUS_SUCCESS);
}

/* Look a name up and compare with the model. */
static void LookUp(const UCHAR *raw, ULONG bytes, ULONG spelling)
{
    WCHAR path[F2_NAME_MAX + 2] = L"\\", other[F2_NAME_MAX + 1];
    UNICODE_STRING name = {0, F2_NAME_MAX * sizeof(WCHAR), path + 1}, have = {0, sizeof(other), other};
    Spell(raw, bytes, &name);
    if (spelling == 1) Check(RtlUpcaseUnicodeString(&name, &name, FALSE) == STATUS_SUCCESS);
    if (spelling == 2) Check(RtlDowncaseUnicodeString(&name, &name, FALSE) == STATUS_SUCCESS);
    path[1 + name.Length / sizeof(WCHAR)] = 0;
    ULONG exact = 0, similar = 0, ino = 0;
    for (ULONG i = 0; i < modelCount; ++i) {
        Spell(model[i].Raw, model[i].Bytes, &have);
        if (!RtlEqualUnicodeString(&name, &have, TRUE)) continue;
        ++similar;
        if (!exact) ino = model[i].Ino;
        if (RtlEqualUnicodeString(&name, &have, FALSE)) ++exact;
    }
    Check(exact < 2);
    F2_CCB resolved;
    F2_NODE node;
    NTSTATUS status = ResolvePath(path, NULL, 0, 0, &resolved, &node);
    if (!similar) Check(status == STATUS_OBJECT_NAME_NOT_FOUND);
    else if (!exact && similar > 1) Check(status == STATUS_OBJECT_NAME_COLLISION);
    else Check(status == STATUS_SUCCESS && node.ino == ino);
    ReleasePath(&resolved);
}

static void StartListing(void)
{
    Handle();
    RtlInitUnicodeString(&ccb.Name, L"\\");
    Check(RunQ(FileNamesInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(ccb.Cursor == 1 && volume.Names);
}

static void ChangedNames(void)
{
    static const UCHAR nobody[] = "zzz";
    UCHAR raw[12], text[200];
    F2_NODE saved = volume.Fs.root, node;
    F2_CCB resolved = {0};
    volume.Fs.root.size = 40960;
    fcb.Node = volume.Fs.root;
    modelled = TRUE;
    modelCount = 0;
    LookUp(nobody, 3, 0);
    Check(volume.Names);
    ULONG calls = nextCalls, found = 0;
    for (ULONG step = 0; step < 60000; ++step) {
        ULONG kind = Random(100), bytes = RandomName(raw), at = ModelIndex(raw, bytes);
        if (kind < 20 && at == modelCount && modelCount < RTL_NUMBER_OF(model)) {
            memcpy(model[at].Raw, raw, bytes);
            model[at].Bytes = bytes;
            model[at].Ino = MODEL_INO + step;
            ++modelCount;
            F2NameAdded(&volume, LINK_ROOT, raw, bytes, MODEL_INO + step);
        } else if (kind < 40 && at < modelCount) {
            model[at] = model[--modelCount];
            F2NameRemoved(&volume, LINK_ROOT, raw, bytes);
        } else if (kind < 50) {
            F2ForgetPaths(&volume); /* Any other change, also one in another directory. */
            F2NameAdded(&volume, LINK_SUB, raw, bytes, MODEL_INO - 1);
            F2NameRemoved(&volume, LINK_SUB, raw, bytes);
        } else if (kind > 50) {
            LookUp(raw, bytes, Random(3));
            ++found;
        }
        Check(volume.Names && nextCalls == calls);
    }
    Check(found > 20000 && modelCount > 50);
    SIZE_T kept = allocations;

    /* It must be the same as an index from a new scan. */
    for (ULONG round = 0; round < 2; ++round) {
        for (ULONG i = 0; i < modelCount; ++i) LookUp(model[i].Raw, model[i].Bytes, i % 3);
        Check((nextCalls == calls) == !round);
        F2DropNames(&volume);
        LookUp(nobody, 3, 0);
    }
    Check(kept > allocations - 2);

    /* If something does not add up, only another scan helps. */
    F2NameRemoved(&volume, LINK_ROOT, nobody, 3);
    Check(!volume.Names && !allocations);
    LookUp(nobody, 3, 0);
    F2NameAdded(&volume, LINK_SUB, nobody, 3, LINK_ROOT); /* A new directory got the number of this one. */
    Check(!volume.Names && !allocations);
    LookUp(nobody, 3, 0);
    ULONG added = 0;
    for (; volume.Names && added < 1000000; ++added) {
        sprintf_s((char *)text, sizeof(text), "%0199lu", added);
        F2NameAdded(&volume, LINK_ROOT, text, 199, MODEL_INO + added);
    }
    Check(added > 15000 && !volume.Names && !allocations);
    LookUp(nobody, 3, 0);
    failAllocation = 1;
    while (failAllocation && volume.Names && added < 1000000) F2NameAdded(&volume, LINK_ROOT, text, 199, MODEL_INO + ++added);
    Check(!failAllocation && !volume.Names && !allocations);
    modelled = FALSE;

    /* A listing builds an index, too. It may be past the place of a new name. */
    syntheticCount = 600;
    StartListing();
    F2NameAdded(&volume, LINK_ROOT, nobody, 3, MODEL_INO);
    Check(!volume.Names);
    while (RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS) Check(written);
    Check(!volume.Names);
    StartListing();
    F2NameAdded(&volume, LINK_SUB, nobody, 3, MODEL_INO);
    F2ForgetPaths(&volume);
    while (RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS) Check(written);
    Check(F2OpenListedId(&volume, 1599, &resolved, &node) == STATUS_SUCCESS);
    ReleasePath(&resolved);
    F2NameRemoved(&volume, LINK_ROOT, (const UCHAR *)"n00001598", 9);
    Check(volume.Names && F2OpenListedId(&volume, 1598, &resolved, &node) == STATUS_NOT_FOUND);
    Check(F2OpenListedId(&volume, 1597, &resolved, &node) == STATUS_SUCCESS);
    ReleasePath(&resolved);
    F2ForgetPaths(&volume); /* The directory may have another path now. */
    Check(F2OpenListedId(&volume, 1599, &resolved, &node) == STATUS_NOT_FOUND && volume.Names);
    F2DropNames(&volume);
    F2DropInodes(&volume);
    Handle();
    syntheticCount = 0;
    volume.Fs.root = saved;
    fcb.Node = saved;
    Check(!allocations);
    puts("PASS names come and go in the index as in a model, and it goes whenever it may be wrong.");
}

static void LargeListing(void)
{
    F2_NODE node;
    F2_CCB resolved;
    F2_NODE saved = volume.Fs.root;
    volume.Fs.root.size = 40960;
    fcb.Node = volume.Fs.root;
    syntheticCount = 600;
    Handle();
    RtlInitUnicodeString(&ccb.Name, L"\\");
    Check(RunQ(FileDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(ccb.Cursor == 1);
    /* An EOF reached by skipping ahead cannot publish a partial index. */
    irp.Parameters.QueryDirectory.FileIndex = syntheticCount;
    Check(RunQ(FileNamesInformation, SL_INDEX_SPECIFIED, sizeof(output), NULL) == STATUS_NO_MORE_FILES);
    Check(F2OpenListedId(&volume, 1000, &resolved, &node) == STATUS_NOT_FOUND);
    ULONG probes = probeCalls;
    Check(ResolvePath(L"\\n00001599", NULL, SL_CASE_SENSITIVE, 0, &resolved, &node) == STATUS_SUCCESS);
    Check(node.ino == 1599 && probeCalls > probes);
    ReleasePath(&resolved);

    /* Filtered scans must index skipped names too. Revisit a short-buffer row. */
    Handle();
    RtlInitUnicodeString(&ccb.Name, L"\\");
    UNICODE_STRING pattern = RTL_CONSTANT_STRING(L"n0000100?");
    Check(RunQ(FileNamesInformation, 0, 14, &pattern) == STATUS_BUFFER_OVERFLOW && ccb.Cursor == 0);
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_NO_MORE_FILES);
    RtlZeroMemory(&resolved, sizeof(resolved));
    Check(F2OpenListedId(&volume, 1599, &resolved, &node) == STATUS_SUCCESS);
    CheckName(L"\\n00001599", resolved.Name.Buffer, resolved.Name.Length);
    Check(resolved.ParentIno == volume.Fs.root.ino);
    ReleasePath(&resolved);
    Handle();
    probes = probeCalls;
    ULONG calls = nextCalls;
    Check(ResolvePath(L"\\N00001599", NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS && node.ino == 1599);
    ReleasePath(&resolved);
    ULONG reads = inodeCalls;
    Check(ResolvePath(L"\\N00001000", NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS && node.ino == 1000);
    ReleasePath(&resolved);
    Check(probeCalls == probes && nextCalls == calls && inodeCalls == reads);
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(inodeCalls == reads);
    F2DropNames(&volume);
    F2DropInodes(&volume);
    Check(!allocations);

    /* Failure to allocate a page must leave the live path usable. */
    Handle();
    irp.Parameters.QueryDirectory.FileIndex = 1;
    failAllocation = 1;
    Check(RunQ(FileDirectoryInformation, SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY,
               sizeof(output), NULL) == STATUS_SUCCESS && !allocations);
    failInode = 1;
    Check(RunQ(FileDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) ==
          STATUS_IO_DEVICE_ERROR && ccb.Cursor == 2);
    Check(RunQ(FileDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(ccb.Cursor == 3);
    /* The same slot now holds a different full inode number. */
    syntheticCount = 40000;
    irp.Parameters.QueryDirectory.FileIndex = 32768 + 2;
    Check(RunQ(FileDirectoryInformation, SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY,
               sizeof(output), NULL) == STATUS_SUCCESS);
    reads = inodeCalls;
    Check(F2ChildInode(&volume, 33770, &node) == F2_OK && node.ino == 33770 && inodeCalls == reads);
    Check(F2ChildInode(&volume, 1002, &node) == F2_OK && node.ino == 1002 && inodeCalls == reads + 1);
    F2DropInodes(&volume);
    Check(F2ChildInode(&volume, 33770, &node) == F2_OK && inodeCalls == reads + 2);
    BatchedListing();
    syntheticCount = 0;
    volume.Fs.root = fcb.Node = saved;
    Handle();
    Check(!allocations);
    puts("PASS large listings, partial scans, filters, retries, cache collisions and release.");
}

static void SingleLinks(void)
{
    F2_CCB handle;
    F2_FCB target = {0};
    F2_NODE *node = &target.Node;
    Check(!volume.LinkIndex);
    Check(ResolvePath(L"\\directory\\child::$DATA", NULL, 0, 0, &handle, node) == STATUS_SUCCESS);
    handle.Fcb = &target;
    Check(handle.ParentIno == LINK_NESTED && node->links == 1 && handle.ThroughLink);
    ULONG calls = nextCalls;
    for (ULONG size = 8; size <= 41; ++size) {
        memset(output, 0xaa, sizeof(output));
        NTSTATUS status = F2QueryFile(&volume, &request, &handle, &file, FileHardLinkInformation,
                                      output, size, &written);
        PFILE_LINKS_INFORMATION info = (PFILE_LINKS_INFORMATION)output;
        Check(status == (size < 40 ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS));
        Check(info->BytesNeeded == 40 && info->EntriesReturned == (size >= 40 ? 1u : 0u));
        Check(written == (size < 40 ? 8u : 40u) && output[written] == 0xaa);
        if (size >= 40) {
            Check(!info->Entry.NextEntryOffset && info->Entry.ParentFileId == LINK_NESTED);
            CheckName(L"Child", info->Entry.FileName, info->Entry.FileNameLength * sizeof(WCHAR));
        }
    }
    Check(F2QueryFile(&volume, &request, &handle, &file, FileHardLinkFullIdInformation, output,
                      sizeof(output), &written) == STATUS_SUCCESS);
    PFILE_LINKS_FULL_ID_INFORMATION full = (PFILE_LINKS_FULL_ID_INFORMATION)output;
    ULONG id[4] = {LINK_NESTED};
    Check(full->EntriesReturned == 1 && !memcmp(&full->Entry.ParentFileId, id, sizeof(id)));
    CheckName(L"Child", full->Entry.FileName, full->Entry.FileNameLength * sizeof(WCHAR));
    Check(!volume.LinkIndex && nextCalls == calls);
    ReleasePath(&handle);

    Check(ResolvePath(L"\\dangling", NULL, 0, FILE_OPEN_REPARSE_POINT, &handle, node) == STATUS_SUCCESS);
    handle.Fcb = &target;
    Check(handle.ParentIno == LINK_ROOT);
    Check(F2QueryLinks(&volume, &request, &handle, FALSE, output, sizeof(output), &written) == STATUS_SUCCESS);
    PFILE_LINKS_INFORMATION link = (PFILE_LINKS_INFORMATION)output;
    Check(link->EntriesReturned == 1 && link->Entry.ParentFileId == LINK_ROOT && !volume.LinkIndex);
    CheckName(L"dangling", link->Entry.FileName, link->Entry.FileNameLength * sizeof(WCHAR));
    ReleasePath(&handle);
    Check(ResolvePath(L"\\chain", NULL, 0, 0, &handle, node) == STATUS_SUCCESS);
    Check(!handle.ParentIno);
    ReleasePath(&handle);
    Check(!allocations);
    puts("PASS single-link parent IDs and short buffers without a namespace walk.");
}

/* Unlike CheckPath, this keeps the volume's name index between opens. */
static void OddPath(PCWSTR path, PCWSTR name, ULONG ino, NTSTATUS expected)
{
    F2_CCB resolved;
    F2_NODE node;
    Check(ResolvePath(path, NULL, 0, 0, &resolved, &node) == expected);
    if (NT_SUCCESS(expected)) {
        CheckName(name, resolved.Name.Buffer, resolved.Name.Length);
        Check(node.ino == ino);
    }
    ReleasePath(&resolved);
}

static void OddNames(void)
{
    static const PCWSTR expected[] = {
        L"a\xF03A" L"b", L"a\xF0EF\xF080\xF0BA" L"b", L"end\xF02E", L"co\xF06E.txt", L"\xF0B0\xF0A1", L"to\xF07C" L"end"
    };
    static const ULONG inodes[] = {ODD_COLON, ODD_LITERAL, ODD_DOT, ODD_DEVICE, ODD_BYTES, ODD_LINK};
    F2_CCB resolved = {0};
    F2_NODE node;
    F2DropNames(&volume);
    for (int indexed = 0; indexed < 2; ++indexed) {
        largeDir = indexed ? ODD_DIR : 0;
        Check(f2_inode(&volume.Fs, ODD_DIR, &fcb.Node) == F2_OK);
        Handle();
        RtlInitUnicodeString(&ccb.Name, L"\\odd\xF03F");
        SkipDots(NULL);
        for (ULONG i = 0; i < RTL_NUMBER_OF(expected); ++i) {
            Check(RunQ(FileIdExtdDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
            PFILE_ID_EXTD_DIR_INFORMATION row = (PFILE_ID_EXTD_DIR_INFORMATION)output;
            Check(*(const ULONG *)&row->FileId == inodes[i]);
            CheckName(expected[i], row->FileName, row->FileNameLength);
        }
        Check(RunQ(FileIdExtdDirectoryInformation, 0, sizeof(output), NULL) == STATUS_NO_MORE_FILES);
        Check((volume.Names != NULL) == (indexed != 0));
        for (ULONG i = 0; i + 1 < RTL_NUMBER_OF(expected); ++i) {
            WCHAR path[64];
            swprintf_s(path, RTL_NUMBER_OF(path), L"\\odd\xF03F\\%s", expected[i]);
            OddPath(path, path, inodes[i], STATUS_SUCCESS);
        }
        OddPath(L"\\ODD\xF03F\\A\xF03A" L"B", L"\\odd\xF03F\\a\xF03A" L"b", ODD_COLON, STATUS_SUCCESS);
        OddPath(L"\\odd\xF03F\\to\xF07C" L"end", L"\\odd\xF03F\\end\xF02E\\x\xF02Ay", ODD_CHILD, STATUS_SUCCESS);
        OddPath(L"\\odd\xF03F\\end.", NULL, 0, STATUS_OBJECT_NAME_NOT_FOUND);
        OddPath(L"\\odd\xF03F\\a:b", NULL, 0, STATUS_OBJECT_NAME_INVALID);
        OddPath(L"\\odd\xF03F\\con.txt", NULL, 0, STATUS_OBJECT_NAME_NOT_FOUND);
        ULONG id[4] = {ODD_CHILD};
        UNICODE_STRING binary = {sizeof(id), sizeof(id), (PWCHAR)id};
        Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS && node.ino == ODD_CHILD);
        CheckName(L"\\odd\xF03F\\end\xF02E\\x\xF02Ay", resolved.Name.Buffer, resolved.Name.Length);
        ReleasePath(&resolved);
        RtlZeroMemory(&resolved, sizeof(resolved));
        F2DropLinkIndex(&volume);
    }
    F2DropNames(&volume);
    F2DropInodes(&volume);
    Handle();

    /* A direct lookup uses the bytes on disk and the key Linux hashed. */
    static const struct { PCWSTR path; const char *raw, *key; ULONG ino; } probes[] = {
        {L"\\odd\xF03F\\a\xF03A" L"b", "a:b", "a:b", ODD_COLON},
        {L"\\odd\xF03F\\a\xF0EF\xF080\xF0BA" L"b", "a\xEF\x80\xBA" "b", "a\xEF\x80\xBA" "b", ODD_LITERAL},
        {L"\\odd\xF03F\\\xF0B0\xF0A1", "\xB0\xA1", "\xB0\xA1", ODD_BYTES},
        {L"\\Folded\\CAF\u00C9\xF03A menu", "CAF\xC3\x89: menu", "cafe\xCC\x81: menu", ODD_FOLDED},
        {L"\\Folded\\RAW\xF0FF", "RAW\xFF", "RAW\xFF", ODD_FOLDED_BYTES},
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(probes); ++i) {
        largeDir = i < 3 ? ODD_DIR : FOLD_DIR;
        ULONG calls = probeCalls;
        OddPath(probes[i].path, probes[i].path, probes[i].ino, STATUS_SUCCESS);
        Check(probeCalls == calls + 1);
        Check(lastProbeLength == strlen(probes[i].raw) && !memcmp(lastProbe, probes[i].raw, lastProbeLength));
        Check(lastKeyLength == strlen(probes[i].key) && !memcmp(lastKey, probes[i].key, lastKeyLength));
        F2DropNames(&volume);
    }
    largeDir = 0;
    CheckPath(L"\\Folded\\cafe\u0301\xF03A MENU", L"\\Folded\\CAF\u00C9\xF03A menu", ODD_FOLDED, F2_FILE, 1);
    CheckPathError(L"\\Folded\\cafe\u0301\xF03A MENU", SL_CASE_SENSITIVE, STATUS_OBJECT_NAME_NOT_FOUND);
    fcb.Node = volume.Fs.root;
    Handle();
    Check(!allocations);
    puts("PASS substituted names in listings, paths, links, IDs, the name index, hashed probes and casefolded directories.");
}

static void SiblingOpens(void)
{
    F2_CCB resolved;
    F2_NODE node;
    largeDir = LINK_NESTED;
    Check(f2_inode(&volume.Fs, largeDir, &node) == F2_OK);
    fcb.Node = node;
    Handle();
    RtlInitUnicodeString(&ccb.Name, L"\\directory");
    ccb.ThroughLink = TRUE;
    while (RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS)
        Check(written);
    Check(volume.Names);
    Check(F2OpenListedId(&volume, LINK_CHILD, &resolved, &node) == STATUS_NOT_FOUND);
    Handle();
    RtlInitUnicodeString(&ccb.Name, L"\\Sub\\Nested");
    while (RunQ(FileNamesInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS)
        Check(written);
    ULONG id[4] = {LINK_CHILD};
    UNICODE_STRING binary = {sizeof(id), sizeof(id), (PWCHAR)id};
    ULONG before = nextCalls, beforeReads = inodeCalls;
    RtlZeroMemory(&resolved, sizeof(resolved));
    Check(F2OpenListedId(&volume, LINK_CHILD + 4096, &resolved, &node) == STATUS_NOT_FOUND);
    Check(inodeCalls == beforeReads);
    Check(F2OpenListedId(&volume, 40, &resolved, &node) == STATUS_NOT_FOUND);
    failAllocation = 1;
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_INSUFFICIENT_RESOURCES);
    failInode = 1;
    Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_IO_DEVICE_ERROR);
    for (USHORT size = 8; size <= 16; size += 8) {
        binary.Length = size;
        RtlZeroMemory(&resolved, sizeof(resolved));
        Check(F2OpenId(&volume, &request, &binary, &resolved, &node) == STATUS_SUCCESS);
        Check(node.ino == LINK_CHILD && resolved.ParentIno == LINK_NESTED);
        CheckName(L"\\Sub\\Nested\\Child", resolved.Name.Buffer, resolved.Name.Length);
        ReleasePath(&resolved);
    }
    Check(!volume.LinkIndex && nextCalls == before);
    puts("PASS listed IDs, canonical paths, collision, symlink exclusion, stale inode I/O and allocation retry.");
    Handle(); /* Release the search pattern, keeping the volume index. */
    /* A symlink to the indexed directory must still be followed each time. */
    for (int i = 0; i < 2; ++i) {
        ULONG calls = nextCalls;
        Check(ResolvePath(L"\\directory\\Child", NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS);
        Check(resolved.ThroughLink && node.ino == LINK_CHILD && nextCalls > calls);
        ReleasePath(&resolved);
    }
    PCWSTR path = L"\\Sub\\Nested\\Child";
    Check(ResolvePath(path, NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS);
    ReleasePath(&resolved);
    ULONG calls = nextCalls, reads = inodeCalls;
    Check(ResolvePath(L"\\Sub\\Nested\\child", NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS);
    CheckName(path, resolved.Name.Buffer, resolved.Name.Length);
    Check(resolved.ParentIno == LINK_NESTED);
    Check(!resolved.ThroughLink && node.ino == LINK_CHILD && nextCalls == calls && inodeCalls == reads + 1);
    ReleasePath(&resolved);
    failInode = 1;
    Check(ResolvePath(path, NULL, 0, 0, &resolved, &node) == STATUS_IO_DEVICE_ERROR);
    ReleasePath(&resolved);
    Check(ResolvePath(L"\\Sub\\Nested\\missing", NULL, 0, 0, &resolved, &node) == STATUS_OBJECT_NAME_NOT_FOUND);
    ReleasePath(&resolved);
    Check(ResolvePath(L"\\Sub\\Nested\\\\Child", NULL, 0, 0, &resolved, &node) == STATUS_OBJECT_NAME_INVALID);
    ReleasePath(&resolved);
    Check(nextCalls == calls);
    Check(ResolvePath(L"\\Sub\\NestedX\\Child", NULL, 0, 0, &resolved, &node) == STATUS_OBJECT_PATH_NOT_FOUND);
    ReleasePath(&resolved);
    Check(ResolvePath(L"\\sub\\Nested\\Child", NULL, SL_CASE_SENSITIVE, 0, &resolved, &node) ==
          STATUS_OBJECT_PATH_NOT_FOUND);
    ReleasePath(&resolved);
    failNext = 1;
    Check(ResolvePath(path, NULL, SL_CASE_SENSITIVE, 0, &resolved, &node) == STATUS_IO_DEVICE_ERROR);
    ReleasePath(&resolved);
    F2DropNames(&volume);
    Check(F2OpenListedId(&volume, LINK_CHILD, &resolved, &node) == STATUS_NOT_FOUND);
    F2DropInodes(&volume);
    failNext = 1;
    CheckPathError(path, 0, STATUS_IO_DEVICE_ERROR);
    largeDir = 0;
    fcb.Node = volume.Fs.root;
    Handle();
    Check(!allocations);
    puts("PASS sibling opens, prefix boundaries, link traversal, case mode, child errors and invalidation.");
}

static void Paths(void)
{
    static VPB testVpb;
    TestLinks = TRUE;
    Check(f2_inode(&volume.Fs, LINK_ROOT, &volume.Fs.root) == F2_OK);
    volume.Vpb = &testVpb;
    HardLinks();
    SingleLinks();
    SharedWalks();
    LargeWalks();
    Indexes();
    CorruptListing();
    ChangedNames();
    LargeListing();
    SiblingOpens();
    OddNames();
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
    CheckPath(L"\\Data.bin::$DATA", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\alias.bin::$data", L"\\Alias.bin", LINK_DATA, F2_FILE, 3);
    CheckPath(L"\\REL::$DaTa", L"\\Data.bin", LINK_DATA, F2_FILE, 3);
    CheckPathError(L"\\Sub::$DATA", 0, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\Sub::$DATA\\Hard.bin", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\Data.bin::$DATA\\", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\Data.bin:Zone.Identifier:$DATA", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\Data.bin:$DATA", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\Data.bin::$DATA::$DATA", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\::$DATA", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"::$DATA", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\data.bin::$DATA", SL_CASE_SENSITIVE, STATUS_OBJECT_NAME_NOT_FOUND);

    CheckPathError(L"\\loop1", 0, STATUS_REPARSE_POINT_NOT_RESOLVED);
    CheckPathError(L"\\escape", 0, STATUS_ACCESS_DENIED);
    /* These are ordinary names to Linux. A Windows path stays on the volume. */
    CheckPathError(L"\\badutf8", 0, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\winpath", 0, STATUS_OBJECT_NAME_NOT_FOUND);
    CheckPathError(L"\\double-root", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\*.*", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\Sub\\Hard.b?n", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\missing\\<x>", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\Sub\\a\tb", 0, STATUS_OBJECT_NAME_INVALID);
    CheckPathError(L"\\forbidden-char", 0, STATUS_OBJECT_NAME_NOT_FOUND);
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
    Check(ResolvePath(L"child::$data", &relative, 0, 0, &resolved, &node) == STATUS_SUCCESS);
    CheckName(L"\\Sub\\Nested\\Child", resolved.Name.Buffer, resolved.Name.Length);
    Check(node.ino == LINK_CHILD);
    ReleasePath(&resolved);
    Check(ResolvePath(L"\\REL::$DATA", NULL, 0, FILE_OPEN_REPARSE_POINT, &resolved, &node)
          == STATUS_OBJECT_NAME_NOT_FOUND);
    ReleasePath(&resolved);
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
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileCaseSensitiveInformation, output,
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
    CheckNameQuery(L"cafe\u0301\xF03A MENU", L"CAF\u00C9\xF03A menu", ODD_FOLDED);
    Handle();
    CheckNameQuery(L"RAW\xF0FF", L"RAW\xF0FF", ODD_FOLDED_BYTES);
    Handle();
    CheckNameQuery(L"*.BIN", NULL, 0);
    Handle();
    CheckNameQuery(L"Str*.txt", L"Stra\u00DFe.txt", FOLD_STREET);

    Check(f2_inode(&volume.Fs, LINK_SUB, &fcb.Node) == F2_OK);
    Handle();
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileCaseSensitiveInformation, output,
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

static NTSTATUS EaQuery(UCHAR flags, ULONG index, PVOID list, ULONG listSize, ULONG size)
{
    memset(output, 0xAA, sizeof(output));
    written = MAXULONG;
    NTSTATUS status = F2QueryEa(&volume, &ccb, flags, index, list, listSize, output, size, &written);
    Check(written <= size);
    for (ULONG i = size; i < sizeof(output); ++i) Check(output[i] == 0xAA);
    return status;
}

static ULONG RequestEa(PUCHAR p, const char *name, BOOLEAN more)
{
    ULONG len = (ULONG)strlen(name);
    PFILE_GET_EA_INFORMATION row = (PFILE_GET_EA_INFORMATION)p;
    ULONG bytes = FIELD_OFFSET(FILE_GET_EA_INFORMATION, EaName) + len + 1;
    row->NextEntryOffset = more ? (bytes + 3) & ~3u : 0;
    row->EaNameLength = (UCHAR)len;
    memcpy(row->EaName, name, len + 1);
    return more ? row->NextEntryOffset : bytes;
}

static void EaRow(ULONG offset, ULONG delta, const char *name, const char *value, USHORT bytes)
{
    PFILE_FULL_EA_INFORMATION row = (PFILE_FULL_EA_INFORMATION)(output + offset);
    ULONG size = (ULONG)(FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName) + strlen(name) + 1 + bytes);
    Check(offset + size <= written && row->NextEntryOffset == delta && row->Flags == 0);
    Check(row->EaNameLength == strlen(name) && !strcmp(row->EaName, name));
    Check(row->EaValueLength == bytes && !memcmp(row->EaName + row->EaNameLength + 1, value, bytes));
    if (delta) {
        Check(delta == ((size + 3) & ~3u));
        for (ULONG i = size; i < delta; ++i) Check(output[offset + i] == 0);
    } else Check(offset + size == written);
}

static UCHAR storedEa[F2_XATTR_MAX];
static ULONG storedBytes, stores;

NTSTATUS F2StoreEa(F2_VCB *v, F2_CCB *c, const FILE_OBJECT *owner, const UCHAR *entries, ULONG bytes)
{
    Check(v == &volume && c == &ccb && owner == &file && bytes <= sizeof(storedEa) && bytes % 4 == 0);
    memcpy(storedEa, entries, storedBytes = bytes);
    ++stores;
    return STATUS_SUCCESS;
}

static ULONG ChangeEa(PUCHAR p, const char *name, const void *value, USHORT bytes, BOOLEAN more)
{
    PFILE_FULL_EA_INFORMATION row = (PFILE_FULL_EA_INFORMATION)p;
    ULONG len = (ULONG)strlen(name), size = FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName) + len + 1 + bytes;
    row->NextEntryOffset = more ? (size + 3) & ~3u : 0;
    row->Flags = 0;
    row->EaNameLength = (UCHAR)len;
    row->EaValueLength = bytes;
    memcpy(row->EaName, name, len + 1);
    if (bytes) memcpy(row->EaName + len + 1, value, bytes);
    return more ? row->NextEntryOffset : size;
}

static NTSTATUS SetEa(PVOID list, ULONG size)
{
    IO_STACK_LOCATION stack = {0};
    stack.FileObject = &file;
    stack.Parameters.SetEa.Length = size;
    written = 0;
    storedBytes = MAXULONG;
    return F2SetEa(&volume, &ccb, &stack, list, &written);
}

/* The entries from the disk that a change must keep, and what it adds. */
static void StoredEa(ULONG kept, const char *raw, ULONG bytes)
{
    uint32_t used;
    static UCHAR before[F2_XATTR_MAX];
    Check(f2_xattrs(&volume.Fs, &fcb.Node, before, sizeof(before), &used) == F2_OK && kept <= used);
    Check(storedBytes == kept + bytes && !memcmp(storedEa, before, kept) && !memcmp(storedEa + kept, raw, bytes));
}

static void ChangedAttributes(void)
{
    DECLSPEC_ALIGN(4) static UCHAR list[F2_XATTR_MAX + 512];
    static UCHAR value[F2_XATTR_MAX];
    ULONG n, all;
    uint32_t words = fcb.Node.xattr_words, size = volume.Fs.block_size, used;
    Check(f2_xattrs(&volume.Fs, &fcb.Node, list, sizeof(list), &used) == F2_OK);
    all = used;
    volume.Writable = TRUE;
    n = ChangeEa(list, "USER.NEW", "ab", 2, FALSE);
    Check(SetEa(list, n) == STATUS_ACCESS_DENIED && !stores);
    ccb.Access |= FILE_WRITE_EA;
    volume.Writable = FALSE;
    Check(SetEa(list, n) == STATUS_MEDIA_WRITE_PROTECTED && !stores);
    volume.Writable = TRUE;
    fcb.Gone = TRUE;
    Check(SetEa(list, n) == STATUS_FILE_DELETED && !stores);
    fcb.Gone = FALSE;
    Check(SetEa(list, n) == STATUS_SUCCESS && stores == 1 && !written);
    StoredEa(all, "\1\3\2\0newab\0\0\0", 12);
    /* Every spelling that a query returns finds its attribute again. */
    n = ChangeEa(list, "user.new~41~7e", "", 1, FALSE);
    Check(SetEa(list, n) == STATUS_SUCCESS);
    StoredEa(all, "\1\5\1\0newA~\0\0\0", 12);
    /* Several at once: replace one, remove others, and add one twice. */
    n = ChangeEa(list, "USER.A1", "other", 5, TRUE);
    n += ChangeEa(list + n, "USER.ABSENT", NULL, 0, TRUE);
    n += ChangeEa(list + n, "USER.B", "1", 1, TRUE);
    n += ChangeEa(list + n, "USER.B", "2", 1, FALSE);
    stores = 0;
    Check(SetEa(list, n) == STATUS_SUCCESS && stores == 1);
    Check(storedBytes == all - 12 + 12 + 8 && !memcmp(storedEa + storedBytes - 20, "\1\2\5\0a1other\0\1\1\1\0b2\0\0", 20));
    n = ChangeEa(list, "USER.~7E~2F~C3~A9._-0", NULL, 0, FALSE);
    Check(SetEa(list, n) == STATUS_SUCCESS && storedBytes < all);

    /* Nothing happens if one entry is wrong, and *written names it. */
    static const char *bad[] = {"USER.", "USERS.X", "SYSTEM.X", "USER.A:B", "USER.~6", "USER.~61", "USER.~4", "USER.~00", "USER.A B", "USER.~2G"};
    stores = 0;
    for (ULONG i = 0; i < RTL_NUMBER_OF(bad); ++i) {
        ULONG first = ChangeEa(list, "USER.FINE", "x", 1, TRUE);
        n = first + ChangeEa(list + first, bad[i], "x", 1, FALSE);
        Check(SetEa(list, n) == STATUS_INVALID_EA_NAME && written == first && !stores);
    }
    n = ChangeEa(list, "USER.X", "x", 1, FALSE);
    Check(SetEa(list, n - 1) == STATUS_EA_LIST_INCONSISTENT && SetEa(list, 8) == STATUS_EA_LIST_INCONSISTENT);
    Check(SetEa(NULL, 0) == STATUS_EA_LIST_INCONSISTENT);
    ((PFILE_FULL_EA_INFORMATION)list)->Flags = FILE_NEED_EA;
    Check(SetEa(list, n) == STATUS_INVALID_PARAMETER);
    ((PFILE_FULL_EA_INFORMATION)list)->Flags = 0;
    ((PFILE_FULL_EA_INFORMATION)list)->NextEntryOffset = 4;
    Check(SetEa(list, n) == STATUS_EA_LIST_INCONSISTENT && !stores);

    /* All words of the inode and one block, without the header, the footer
     * and the zeros at the end. */
    volume.Fs.block_size = F2_BLOCK;
    ULONG room = words * 4 + F2_BLOCK - 24 - 24 - 4 - all;
    n = ChangeEa(list, "USER.FULL", value, (USHORT)(room - 8), FALSE);
    Check(SetEa(list, n) == STATUS_SUCCESS && storedBytes == all + room);
    n = ChangeEa(list, "USER.FULL", value, (USHORT)(room - 7), FALSE);
    stores = 0;
    Check(SetEa(list, n) == STATUS_EA_TOO_LARGE && !stores);
    n = ChangeEa(list, "USER.FULL", value, F2_XATTR_MAX - 1, FALSE);
    Check(SetEa(list, n) == STATUS_EA_TOO_LARGE && !stores);
    volume.Fs.block_size = size;
    volume.Writable = FALSE;
    ccb.Access &= ~FILE_WRITE_EA;
}

static F2_NEW_EA newEa;

static NTSTATUS NewEa(PVOID list, ULONG size, const F2_NODE *old, ULONG options)
{
    IRP create = {0};
    IO_STACK_LOCATION stack = {0};
    create.AssociatedIrp.SystemBuffer = list;
    stack.Parameters.Create.EaLength = size;
    stack.Parameters.Create.Options = options;
    if (newEa.Entries) ExFreePoolWithTag(newEa.Entries, F2_TAG);
    RtlZeroMemory(&newEa, sizeof(newEa));
    return F2NewEa(&volume, &create, &stack, old, &newEa);
}

/* A list in a create request, for a new file and for one that it replaces. */
static void CreatedAttributes(void)
{
    DECLSPEC_ALIGN(4) static UCHAR list[F2_XATTR_MAX + 512];
    static UCHAR hidden[F2_XATTR_MAX], value[F2_XATTR_MAX];
    uint32_t used, kept = 0, size = volume.Fs.block_size;
    ULONG n;
    Check(f2_xattrs(&volume.Fs, &fcb.Node, list, sizeof(list), &used) == F2_OK);
    for (ULONG at = 0, step; at < used; at += step) {
        step = (4u + list[at + 1] + list[at + 2] + (list[at + 3] << 8) + 3u) & ~3u;
        if (list[at] == 1) continue;
        memcpy(hidden + kept, list + at, step);
        kept += step;
    }
    Check(kept && kept < used);
    Check(NewEa(NULL, 0, NULL, FILE_NO_EA_KNOWLEDGE) == STATUS_SUCCESS && !newEa.Entries);
    n = ChangeEa(list, "user.new", "ab", 2, TRUE);
    n += ChangeEa(list + n, "$Kernel.Purge.X", "xyz", 3, TRUE);
    n += ChangeEa(list + n, "USER.GONE", NULL, 0, TRUE);
    n += ChangeEa(list + n, "USER.A1", "1", 1, FALSE);
    Check(NewEa(list, n, NULL, FILE_NO_EA_KNOWLEDGE) == STATUS_ACCESS_DENIED);
    Check(NewEa(list, n, NULL, 0) == STATUS_SUCCESS);
    Check(newEa.Bytes == 20 && !memcmp(newEa.Entries, "\1\3\2\0newab\0\0\0\1\2\1\0a11\0", 20));
    /* Those that Windows does not see stay with the old file. */
    Check(NewEa(list, n, &fcb.Node, 0) == STATUS_SUCCESS && newEa.Bytes == kept + 20);
    Check(!memcmp(newEa.Entries, hidden, kept) && !memcmp(newEa.Entries + kept, "\1\3\2\0newab\0\0\0\1\2\1\0a11\0", 20));
    n = ChangeEa(list, "USER.GONE", NULL, 0, FALSE);
    Check(NewEa(list, n, &fcb.Node, 0) == STATUS_SUCCESS && newEa.Bytes == kept);
    Check(NewEa(list, n, NULL, 0) == STATUS_SUCCESS && newEa.Entries && !newEa.Bytes);

    /* Programs try again without attributes if the volume cannot keep them all. */
    static const char *bad[] = {"FOO", "$CI.X", "$KERNEL", "$KERNEL.", "USER.", "USER.A:B", "USER.~61"};
    for (ULONG i = 0; i < RTL_NUMBER_OF(bad); ++i) {
        n = ChangeEa(list, "USER.FINE", "x", 1, TRUE);
        n += ChangeEa(list + n, bad[i], "x", 1, FALSE);
        Check(NewEa(list, n, i % 2 ? &fcb.Node : NULL, 0) == STATUS_EAS_NOT_SUPPORTED);
    }
    n = ChangeEa(list, "USER.X", "x", 1, FALSE);
    Check(NewEa(list, n - 1, NULL, 0) == STATUS_EA_LIST_INCONSISTENT);
    Check(NewEa(NULL, n, NULL, 0) == STATUS_EA_LIST_INCONSISTENT);
    ((PFILE_FULL_EA_INFORMATION)list)->Flags = FILE_NEED_EA;
    Check(NewEa(list, n, NULL, 0) == STATUS_EAS_NOT_SUPPORTED);
    volume.Fs.block_size = F2_BLOCK;
    ULONG room = fcb.Node.xattr_words * 4 + F2_BLOCK - 24 - 24 - 4 - kept;
    n = ChangeEa(list, "USER.FULL", value, (USHORT)(room - 8), FALSE);
    Check(NewEa(list, n, &fcb.Node, 0) == STATUS_SUCCESS && newEa.Bytes == kept + room);
    n = ChangeEa(list, "USER.FULL", value, (USHORT)(room - 7), FALSE);
    Check(NewEa(list, n, &fcb.Node, 0) == STATUS_EAS_NOT_SUPPORTED);
    n = ChangeEa(list, "USER.FULL", value, F2_XATTR_MAX - 1, FALSE);
    Check(NewEa(list, n, NULL, 0) == STATUS_EAS_NOT_SUPPORTED);
    volume.Fs.block_size = size;
    Check(NewEa(NULL, 0, NULL, 0) == STATUS_SUCCESS);
}

static void ExtendedAttributes(void)
{
    DECLSPEC_ALIGN(4) UCHAR list[512] = {0};
    ULONG n, len;
    EaMode = TRUE;
    Handle();
    Check(f2_inode(&volume.Fs, 10, &fcb.Node) == F2_OK);
    Check(EaQuery(0, 0, NULL, 0, 200) == STATUS_ACCESS_DENIED && !written);
    ccb.Access |= FILE_READ_EA;
    /* 19, 17 and 34 bytes, with a 4-byte-aligned size reported for each. */
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileEaInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(((PFILE_EA_INFORMATION)output)->EaSize == 76);
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileAllInformation, output, sizeof(output), &written) == STATUS_SUCCESS);
    Check(((PFILE_ALL_INFORMATION)output)->EaInformation.EaSize == 76);
    Check(EaQuery(0, 0, NULL, 0, 18) == STATUS_BUFFER_TOO_SMALL && !written && !ccb.EaCursor);
    Check(EaQuery(0, 0, NULL, 0, 19) == STATUS_BUFFER_OVERFLOW && ccb.EaCursor == 1);
    EaRow(0, 0, "USER.A1", "x\0z", 3);
    Check(EaQuery(SL_RETURN_SINGLE_ENTRY, 0, NULL, 0, 100) == STATUS_SUCCESS && ccb.EaCursor == 2);
    EaRow(0, 0, "USER.~41", "", 0);
    Check(EaQuery(0, 0, NULL, 0, 100) == STATUS_SUCCESS && ccb.EaCursor == 3);
    EaRow(0, 0, "USER.~7E~2F~C3~A9._-0", "last", 4);
    Check(EaQuery(0, 0, NULL, 0, 100) == STATUS_NO_MORE_EAS && !written);
    Check(EaQuery(SL_RESTART_SCAN, 0, NULL, 0, 74) == STATUS_SUCCESS && written == 74);
    EaRow(0, 20, "USER.A1", "x\0z", 3);
    EaRow(20, 20, "USER.~41", "", 0);
    EaRow(40, 0, "USER.~7E~2F~C3~A9._-0", "last", 4);
    Check(EaQuery(SL_INDEX_SPECIFIED, 0, NULL, 0, 100) == STATUS_NONEXISTENT_EA_ENTRY);
    Check(EaQuery(SL_INDEX_SPECIFIED, 4, NULL, 0, 100) == STATUS_NO_MORE_EAS);
    Check(EaQuery(SL_INDEX_SPECIFIED, 5, NULL, 0, 100) == STATUS_NONEXISTENT_EA_ENTRY);
    Check(EaQuery(SL_INDEX_SPECIFIED | SL_RETURN_SINGLE_ENTRY | SL_RESTART_SCAN, 2, NULL, 0, 100) == STATUS_SUCCESS);
    EaRow(0, 0, "USER.~41", "", 0);

    n = RequestEa(list, "absent", TRUE);
    n += RequestEa(list + n, "user.a1", TRUE);
    n += RequestEa(list + n, "UsER.A1", FALSE);
    Check(EaQuery(SL_INDEX_SPECIFIED, 99, list, n, 100) == STATUS_SUCCESS && ccb.EaCursor == 2);
    EaRow(0, 16, "ABSENT", "", 0);
    EaRow(16, 0, "USER.A1", "x\0z", 3);
    Check(EaQuery(0, 0, list, n, 19) == STATUS_BUFFER_OVERFLOW && written == 0 && ccb.EaCursor == 2);
    for (ULONG j = 0; j < 19; ++j) Check(output[j] == 0xAA);
    Check(EaQuery(SL_RETURN_SINGLE_ENTRY, 0, list, n, 15) == STATUS_SUCCESS);
    EaRow(0, 0, "ABSENT", "", 0);
    Check(EaQuery(0, 0, list, n - 1, 100) == STATUS_EA_LIST_INCONSISTENT && !written);
    ((PFILE_GET_EA_INFORMATION)list)->NextEntryOffset = 6;
    Check(EaQuery(0, 0, list, n, 100) == STATUS_EA_LIST_INCONSISTENT);
    ((PFILE_GET_EA_INFORMATION)list)->NextEntryOffset = MAXULONG;
    Check(EaQuery(0, 0, list, n, 100) == STATUS_EA_LIST_INCONSISTENT);
    len = RequestEa(list, "bad:name", FALSE);
    Check(EaQuery(0, 0, list, len, 100) == STATUS_INVALID_EA_NAME);
    list[len - 1] = '!';
    Check(EaQuery(0, 0, list, len, 100) == STATUS_EA_LIST_INCONSISTENT);
    /* A full 64 KiB list with a late match, many duplicates and two
     * different names ("A_" and "B@") in the same hash bucket. */
    DECLSPEC_ALIGN(4) static UCHAR large[65536];
    ULONG end = 0;
    while (end < sizeof(large) - 16)
        end += RequestEa(large + end, end ? "B@" : "A_", TRUE);
    end += RequestEa(large + end, "USER.A1", FALSE);
    Check(EaQuery(0, 0, large, sizeof(large), 100) == STATUS_SUCCESS);
    EaRow(0, 12, "A_", "", 0);
    EaRow(12, 12, "B@", "", 0);
    EaRow(24, 0, "USER.A1", "x\0z", 3);
    Check(EaQuery(0, 0, large, end - 1, 100) == STATUS_EA_LIST_INCONSISTENT);
    Check(EaQuery(0, 0, large, sizeof(large) + 1, 100) == STATUS_EA_LIST_INCONSISTENT);
    Check(EaQuery(0, 0, NULL, 0, 100) == STATUS_SUCCESS);
    EaRow(0, 0, "USER.~7E~2F~C3~A9._-0", "last", 4);
    ChangedAttributes();
    CreatedAttributes();
    fcb.Node.xattr_words = 0;
    Check(EaQuery(SL_RESTART_SCAN, 0, NULL, 0, 100) == STATUS_NO_EAS_ON_FILE);
    fcb.Node.xattr_words = 1;
    EaError = F2_BAD;
    Check(EaQuery(0, 0, NULL, 0, 100) == STATUS_FILE_CORRUPT_ERROR && !written);
    EaError = F2_IO;
    Check(F2QueryFile(&volume, &request, &ccb, &file, FileAllInformation, output, sizeof(output), &written) ==
          STATUS_IO_DEVICE_ERROR && !written);
    fcb.Node.kind = F2_DIR;
    fcb.Node.xattr_words = 0;
    volume.Fs.root.ino = fcb.Node.ino; /* The root has no dot entries. */
    Handle();
    EaError = F2_BAD;
    Check(RunQ(FileFullDirectoryInformation, 0, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(((PFILE_FULL_DIR_INFORMATION)output)->NextEntryOffset && !((PFILE_FULL_DIR_INFORMATION)output)->EaSize);
    EaError = F2_IO;
    Handle();
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_IO_DEVICE_ERROR);
    EaError = F2_OK;
    Handle();
    Check(RunQ(FileIdExtdDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(((PFILE_ID_EXTD_DIR_INFORMATION)output)->EaSize == 76);
    /* A suppressed EA error must not become a persistent zero in a large
     * directory. Retry I/O failures and reuse only a successful size. */
    fcb.Node.ino = volume.Fs.root.ino = 3;
    fcb.Node.size = 40960;
    fcb.Node.inline_data = 0;
    Handle();
    EaError = F2_BAD;
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(!((PFILE_FULL_DIR_INFORMATION)output)->EaSize);
    Handle();
    EaError = F2_IO;
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_IO_DEVICE_ERROR);
    Handle();
    EaError = F2_OK;
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(((PFILE_FULL_DIR_INFORMATION)output)->EaSize == 76);
    Handle();
    EaError = F2_IO;
    Check(RunQ(FileFullDirectoryInformation, SL_RETURN_SINGLE_ENTRY, sizeof(output), NULL) == STATUS_SUCCESS);
    Check(((PFILE_FULL_DIR_INFORMATION)output)->EaSize == 76);
    F2DropNames(&volume);
    F2DropInodes(&volume);
    EaError = F2_OK;
    EaMode = FALSE;
    Handle();
    Check(allocations == 0);
    puts("PASS WDK EA visibility, escaping, list validation, aligned sizes, continuation, indexing, changes and errors.");
}

static uint64_t deviceFault;
static ULONG deviceCalls, deviceUnits;

static int ReadDevice(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    const F2_VCB *v = context;
    Check(!pushLock); /* Others must not wait for the disk. */
    Check(count && block + count <= v->Fs.bytes / F2_BLOCK && (count == 1 || count <= v->Io.BounceBlocks));
    ++deviceCalls;
    deviceUnits += count;
    if (deviceFault >= block && deviceFault < block + count) return count > 1 ? F2_BATCH_IO : F2_IO;
    for (uint32_t i = 0; i < count * (F2_BLOCK / 8); ++i)
        ((uint64_t *)out)[i] = (block + i / (F2_BLOCK / 8)) * 1000 + i % (F2_BLOCK / 8);
    return F2_OK;
}

static int CachedRead(uint64_t block, uint32_t count, uint8_t *out)
{
    int code = F2CachedRead(&volume, &volume.Io, ReadDevice, &volume, block, count, out);
    Check(!pushLock);
    return code;
}

static void CachedBlock(uint64_t block, uint32_t count, uint8_t *out, ULONG calls)
{
    ULONG before = deviceCalls;
    Check(CachedRead(block, count, out) == F2_OK && deviceCalls - before == calls);
    for (uint32_t i = 0; i < count * (F2_BLOCK / 8); ++i)
        Check(((uint64_t *)out)[i] == (block + i / (F2_BLOCK / 8)) * 1000 + i % (F2_BLOCK / 8));
}

static void CachedBlocks(void)
{
    static DECLSPEC_ALIGN(8) uint8_t bounce[32 * F2_BLOCK], out[4 * F2_BLOCK];
    uint64_t bytes = volume.Fs.bytes;
    deviceFault = MAXULONGLONG;
    volume.Io.Bounce = bounce;
    volume.Io.BounceBlocks = 32;
    volume.Fs.bytes = 37 * F2_BLOCK + 100;
    CachedBlock(5, 1, out, 1);
    Check(deviceUnits == 16);
    for (uint64_t i = 0; i < 16; ++i) CachedBlock(i, 1, out, 0);
    /* The transfer buffer as destination must not spoil the neighbors. */
    CachedBlock(29, 1, bounce, 1);
    for (uint64_t i = 16; i < 32; ++i) CachedBlock(i, 1, out, 0);
    CachedBlock(26, 1, bounce, 0);
    deviceUnits = 0;
    CachedBlock(36, 1, out, 1); /* The group ends with the volume. */
    Check(deviceUnits == 5);
    CachedBlock(32, 4, out, 0);

    /* Report an error only for the requested block, and keep nothing. */
    volume.Fs.bytes = (uint64_t)1 << 40;
    deviceFault = 58;
    CachedBlock(57, 1, out, 2);
    CachedBlock(57, 1, out, 2);
    Check(CachedRead(58, 1, out) == F2_IO);
    Check(CachedRead(56, 4, out) == F2_BATCH_IO);
    deviceFault = MAXULONGLONG;
    CachedBlock(56, 4, out, 1);
    CachedBlock(60, 4, bounce, 0);
    volume.Io.BounceBlocks = 1;
    CachedBlock(72, 1, out, 1);
    CachedBlock(72, 1, out, 1);
    volume.Io.BounceBlocks = 32;

    /* Three times the capacity. A block in constant use stays, and blocks
     * that were asked for outlast the neighbors read with them. */
    for (uint64_t i = 128; i < 128 + 3 * 4096; i += 16) {
        CachedBlock(i + i / 16 % 16, 1, out, 1);
        CachedBlock(5, 1, out, 0);
        if (i >= 128 + 4096 + 2048) {
            uint64_t old = i - 4096 - 512;
            CachedBlock(old + old / 16 % 16, 1, out, 0);
        }
    }
    CachedBlock(((uint64_t)1 << 28) - 1, 1, out, 1);
    Check(allocations == 257);
    /* A change also reaches the copies, and only those. Another reader brings
     * its own transfer buffer. */
    memset(out, 0xa5, sizeof(out));
    F2UpdateBlocks(&volume, 4, 2, out);
    F2UpdateBlocks(&volume, 20000, 1, out);
    ULONG calls = deviceCalls;
    static DECLSPEC_ALIGN(8) uint8_t own[32 * F2_BLOCK], page[F2_BLOCK];
    F2_BLOCK_IO other = {own, 32};
    Check(F2CachedRead(&volume, &other, ReadDevice, &volume, 5, 1, page) == F2_OK && deviceCalls == calls);
    Check(RtlEqualMemory(page, out, F2_BLOCK));
    memset(bounce, 0x77, sizeof(bounce));
    Check(F2CachedRead(&volume, &other, ReadDevice, &volume, 20000, 1, page) == F2_OK && deviceCalls == calls + 1);
    Check(*(uint64_t *)page == 20000 * 1000 && bounce[0] == 0x77 && bounce[sizeof(bounce) - 1] == 0x77);
    F2DropBlocks(&volume);
    F2DropBlocks(&volume);
    Check(!allocations && !volume.Blocks && !pushLock);

    /* Without memory for the index, a chunk or more chunks, reads still work. */
    for (ULONG i = 1; i <= 4; ++i) {
        failAllocation = i;
        for (uint64_t n = 0; n < 512; ++n) Check(CachedRead(n * 5 % 512, 1, out) == F2_OK && *(uint64_t *)out == n * 5 % 512 * 1000);
        Check(!failAllocation);
        F2DropBlocks(&volume);
        Check(!allocations);
    }
    volume.Io.Bounce = NULL;
    volume.Io.BounceBlocks = 0;
    volume.Fs.bytes = bytes;
    puts("PASS cached blocks, read-around, shared transfer buffer, errors, eviction and low memory.");
}

static ULONG wholeCalls;
static BOOLEAN wholeFails;
static void (*wholeHook)(void);
static uint8_t smallOut[F2_CACHED_SIZE];

static uint8_t SmallByte(ULONG ino, uint64_t offset) { return (uint8_t)(ino * 31 + offset + offset / 251); }

BOOLEAN F2ReadWhole(F2_VCB *v, const F2_NODE *node, const F2_VERITY *proof, PUCHAR out, PIRP source)
{
    Check(v == &volume && source == &request && proof == (node->verity ? (const F2_VERITY *)output : NULL));
    Check(!pushLock); /* Gate can be released here. */
    ++wholeCalls;
    void (*hook)(void) = wholeHook;
    wholeHook = NULL;
    if (hook) hook();
    for (uint64_t i = 0; i < node->size; ++i) out[i] = SmallByte(node->ino, i);
    return !wholeFails;
}

static void SmallRead(ULONG ino, uint64_t size, uint64_t offset, uint32_t length, ULONG calls)
{
    F2_NODE node = {0};
    uint32_t done = 0;
    ULONG before = wholeCalls;
    node.ino = ino;
    node.block = ino + 7;
    node.size = size;
    node.verity = ino % 2;
    memset(smallOut, 0xA5, sizeof(smallOut));
    Check(F2TrySmallRead(&volume, &node, node.verity ? (const F2_VERITY *)output : NULL, offset, smallOut, length, &done, &request));
    Check(wholeCalls - before == calls && done == min(length, size - offset));
    for (uint32_t i = 0; i < done; ++i) Check(smallOut[i] == SmallByte(ino, offset + i));
    Check(done == sizeof(smallOut) || smallOut[done] == 0xA5);
    Check(!pushLock);
}

/* The path without Gate never reads, allocates or waits for a read. */
static BOOLEAN SmallCopy(ULONG ino, uint64_t size, uint64_t offset, uint32_t length)
{
    F2_NODE node = {0};
    uint32_t done = 0;
    ULONG before = wholeCalls;
    SIZE_T held = allocations;
    node.ino = ino;
    node.block = ino + 7;
    node.size = size;
    memset(smallOut, 0xA5, sizeof(smallOut));
    BOOLEAN copied = F2CopyContents(&volume, &node, offset, smallOut, length, &done);
    Check(wholeCalls == before && allocations == held && !pushLock);
    Check(done == (copied ? min(length, size - offset) : 0));
    for (uint32_t i = 0; i < done; ++i) Check(smallOut[i] == SmallByte(ino, offset + i));
    Check(smallOut[done] == 0xA5);
    return copied;
}

static void SmallOther(void)
{
    SmallRead(900, 5000, 0, 5000, 1);
    memset(smallOut, 0xA5, sizeof(smallOut));
}
static void SmallVerified(void) { ++volume.LinkEpoch; }

static void SmallFiles(void)
{
    F2_NODE node = {0};
    uint32_t done = 0;
    Check(!allocations);
    Check(!SmallCopy(500, 5000, 0, 5000));
    SmallRead(500, 5000, 100, 50, 1);
    Check(SmallCopy(500, 5000, 0, 5000) && SmallCopy(500, 5000, 4990, 100));
    Check(!SmallCopy(500, 5000, 5000, 1) && !SmallCopy(500, 5001, 0, 1) && !SmallCopy(501, 5000, 0, 1));
    Check(!SmallCopy(500, F2_CACHED_SIZE, 0, 1));
    SmallRead(500, 5000, 0, 5000, 0);
    SmallRead(500, 5000, 4990, 100, 0);
    SmallRead(500 + 1024, 5000, 0, 5000, 1); /* Same bucket */
    SmallRead(500, 5000, 1, 4999, 0);
    SmallRead(501, 1, 0, 1, 1);
    SmallRead(502, F2_CACHED_SIZE - 1, 3, 70000, 1);
    SmallRead(502, F2_CACHED_SIZE - 1, F2_CACHED_SIZE - 2, 5, 0);
    Check(allocations == 5);
    node.ino = 503;
    node.size = F2_CACHED_SIZE;
    Check(!F2TrySmallRead(&volume, &node, NULL, 0, smallOut, 1, &done, &request));
    node.size = 10;
    Check(!F2TrySmallRead(&volume, &node, NULL, 10, smallOut, 1, &done, &request));
    Check(!F2TrySmallRead(&volume, &node, NULL, 0, smallOut, 0, &done, &request));
    /* The same number with another inode block or size is another file. */
    SmallRead(500, 5001, 0, 5001, 1);
    ULONG calls = wholeCalls;
    node.ino = 500;
    node.size = 5000;
    node.block = 1;
    Check(F2TrySmallRead(&volume, &node, NULL, 0, smallOut, 9, &done, &request) && wholeCalls == calls + 1);
    Check(allocations == 7);
    /* An error leaves the request to the caller and keeps nothing. */
    wholeFails = TRUE;
    node.ino = 600;
    Check(!F2TrySmallRead(&volume, &node, NULL, 0, smallOut, 9, &done, &request) && allocations == 7);
    wholeFails = FALSE;
    /* While the volume is released, another request can keep the same file
     * and verification can drop everything. */
    wholeHook = SmallOther;
    SmallRead(900, 5000, 10, 100, 2);
    Check(allocations == 8);
    SmallRead(900, 5000, 0, 5000, 0);
    wholeHook = SmallVerified;
    SmallRead(902, 5000, 0, 5000, 1);
    SmallRead(902, 5000, 0, 5000, 1);
    SmallRead(902, 5000, 0, 5000, 0);
    F2DropContents(&volume);
    F2DropContents(&volume);
    Check(!allocations && !volume.Contents && !SmallCopy(500, 5000, 0, 1));

    /* 100,000 bytes take 25 pages, so 327 files fit. Keep one in use. */
    for (ULONG i = 0; i < 400; ++i) {
        SmallRead(2000 + i, 100000, i, 16, 1);
        Check(SmallCopy(2000, 100000, 0, 16));
    }
    Check(allocations == 328);
    for (ULONG i = 400 - 326; i < 400; ++i) SmallRead(2000 + i, 100000, 0, 1, 0);
    SmallRead(2001, 100000, 0, 1, 1);
    Check(allocations == 328); /* All were in use, so one pass cleared them and took the oldest. */
    F2DropContents(&volume);
    Check(!allocations);

    failAllocation = 1;
    Check(!F2TrySmallRead(&volume, &node, NULL, 0, smallOut, 9, &done, &request) && !allocations);
    failAllocation = 2;
    SmallRead(700, 300, 0, 300, 1);
    Check(!allocations);
    puts("PASS small file contents, races while released, errors, eviction and low memory.");
}

static BOOLEAN HasChild(ULONG parent, BOOLEAN sensitive, PCWSTR text, ULONG ino)
{
    F2_NODE node = {0};
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, text);
    if (!FindChild(&volume, parent, sensitive, &name, &node)) return FALSE;
    Check(node.ino == ino && node.block == ino + 7 && node.size == 3 * (uint64_t)ino);
    return TRUE;
}

static void AddChild(ULONG parent, BOOLEAN sensitive, PCWSTR text, ULONG ino)
{
    F2_NODE node = {0};
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, text);
    node.ino = ino;
    node.block = ino + 7;
    node.size = 3 * (uint64_t)ino;
    KeepChild(&volume, parent, sensitive, &name, &node);
}

/* Like CheckPath, but the names stay in memory. */
static void KnownPath(PCWSTR path)
{
    F2_CCB resolved;
    F2_NODE node;
    Check(ResolvePath(path, NULL, 0, 0, &resolved, &node) == STATUS_SUCCESS);
    CheckName(L"\\Sub\\Nested\\Child", resolved.Name.Buffer, resolved.Name.Length);
    Check(node.ino == LINK_CHILD && node.kind == F2_FILE && resolved.ParentIno == LINK_NESTED);
    ReleasePath(&resolved);
}

static void KnownNames(void)
{
    WCHAR text[F2_NAME_MAX + 1];
    F2_CCB resolved;
    F2_NODE node;
    Check(!allocations && !HasChild(3, FALSE, L"a", 10));
    AddChild(3, FALSE, L"a", 10);
    AddChild(3, FALSE, L"A", 11);
    AddChild(3, TRUE, L"a", 12);
    AddChild(4, FALSE, L"a", 13);
    Check(HasChild(3, FALSE, L"a", 10) && HasChild(3, FALSE, L"A", 11));
    Check(HasChild(3, TRUE, L"a", 12) && HasChild(4, FALSE, L"a", 13));
    Check(!HasChild(3, TRUE, L"A", 0) && !HasChild(5, FALSE, L"a", 0) && !HasChild(3, FALSE, L"aa", 0) && !HasChild(3, FALSE, L"", 0));
    Check(allocations == 2);
    /* The longest names fill the pages first. Go around one and a half times. */
    for (ULONG i = 0; i < F2_NAME_MAX; ++i) text[i] = L'n';
    text[F2_NAME_MAX] = 0;
    const ULONG row = RowBytes(F2_NAME_MAX * sizeof(WCHAR)), each = PAGE_BYTES / row, all = MAX_PAGES * each;
    for (ULONG i = 0; i < all + all / 2; ++i) {
        text[i % 7] = (WCHAR)(L'a' + i % 26);
        AddChild(100 + i, FALSE, text, 1000 + i);
        Check(HasChild(100 + i, FALSE, text, 1000 + i));
        text[i % 7] = L'n';
    }
    ULONG present = 0;
    for (ULONG i = 0; i < all + all / 2; ++i) {
        text[i % 7] = (WCHAR)(L'a' + i % 26);
        BOOLEAN found = HasChild(100 + i, FALSE, text, 1000 + i);
        Check(found || i < all / 2 + each);
        present += found;
        text[i % 7] = L'n';
    }
    Check(present <= all && present >= all - each && !HasChild(3, FALSE, L"a", 10));
    Check(allocations == 1 + MAX_PAGES);
    F2DropChildren(&volume);
    F2DropChildren(&volume);
    Check(!allocations && !volume.Children);

    failAllocation = 1;
    AddChild(3, FALSE, L"a", 10);
    Check(!allocations && !HasChild(3, FALSE, L"a", 10));
    failAllocation = 2;
    AddChild(3, FALSE, L"a", 10);
    Check(allocations == 1 && !HasChild(3, FALSE, L"a", 10));
    AddChild(3, FALSE, L"a", 10);
    Check(allocations == 2 && HasChild(3, FALSE, L"a", 10));
    F2DropChildren(&volume);

    /* A path that was resolved before needs neither the directories nor the
     * inodes. Another spelling still finds the one on the disk. */
    TestLinks = useChildren = TRUE;
    KnownPath(L"\\Sub\\Nested\\Child");
    ULONG searches = nextCalls + probeCalls, inodes = inodeCalls;
    KnownPath(L"\\Sub\\Nested\\Child");
    Check(nextCalls + probeCalls == searches && inodeCalls == inodes);
    KnownPath(L"\\SUB\\nested\\CHILD");
    Check(nextCalls + probeCalls > searches);
    Check(ResolvePath(L"\\SUB\\Nested\\Child", NULL, SL_CASE_SENSITIVE, 0, &resolved, &node) == STATUS_OBJECT_PATH_NOT_FOUND);
    ReleasePath(&resolved);
    Check(ResolvePath(L"\\Sub\\Nested\\Child\\more", NULL, 0, 0, &resolved, &node) == STATUS_NOT_A_DIRECTORY);
    ReleasePath(&resolved);
    TestLinks = useChildren = FALSE;
    F2DropChildren(&volume);
    F2DropNames(&volume);
    Check(!allocations);
    puts("PASS known names, case, replacement of the oldest, low memory and repeated paths.");
}

/* The disk behind the write buffer, and what the volume should show. Each
 * block repeats one number. */
#define PLATTER 1600u
#define LOGS_END 1200u /* Blocks after that change in place. */
static ULONG64 platter[PLATTER][F2_BLOCK / sizeof(ULONG64)], page[F2_WRITE_BLOCKS][F2_BLOCK / sizeof(ULONG64)];
static ULONG64 truth[PLATTER];
static ULONG sentRuns, sentBlocks;
static NTSTATUS sendStatus;

NTSTATUS F2WriteDevice(F2_VCB *v, uint64_t block, uint32_t count, PVOID data)
{
    Check(v == &volume && count && count <= F2_WRITE_BLOCKS && block < PLATTER && count <= PLATTER - block);
    if (!NT_SUCCESS(sendStatus)) return sendStatus;
    memcpy(platter[block], data, (size_t)count * F2_BLOCK);
    ++sentRuns;
    sentBlocks += count;
    return STATUS_SUCCESS;
}

/* A disk that takes a run at the latest moment, when somebody waits for it. Until
 * then its blocks must stay the same, and no other run may have one of them. */
static struct { const F2_TRANSFER *Transfer; F2_WRITE_RUN Run; UCHAR Copy[F2_WRITE_BLOCKS * F2_BLOCK]; } moving[F2_WRITE_BUFFERS + 16];
static ULONG movingRuns, mostMoving;
static BOOLEAN noRequest; /* No memory for one. */

VOID F2StartRun(F2_VCB *v, const F2_WRITE_RUN *run, F2_TRANSFER *t)
{
    t->Thread = NULL;
    if (noRequest) return;
    for (ULONG i = 0; i < movingRuns; ++i)
        Check(run->First + run->Count <= moving[i].Run.First || moving[i].Run.First + moving[i].Run.Count <= run->First);
    Check(run->Count && movingRuns < RTL_NUMBER_OF(moving));
    moving[movingRuns].Transfer = t;
    moving[movingRuns].Run = *run;
    memcpy(moving[movingRuns].Copy, v->Out.Data + (SIZE_T)run->Data * F2_BLOCK, (size_t)run->Count * F2_BLOCK);
    ++movingRuns;
    mostMoving = max(mostMoving, movingRuns);
    t->Thread = (PETHREAD)v;
}

NTSTATUS F2FinishRun(F2_VCB *v, F2_TRANSFER *t)
{
    if (!t->Thread) return STATUS_INSUFFICIENT_RESOURCES;
    ULONG i = 0;
    while (i < movingRuns && moving[i].Transfer != t) ++i;
    Check(i < movingRuns);
    PUCHAR data = v->Out.Data + (SIZE_T)moving[i].Run.Data * F2_BLOCK;
    Check(!memcmp(moving[i].Copy, data, (size_t)moving[i].Run.Count * F2_BLOCK));
    NTSTATUS status = F2WriteDevice(v, moving[i].Run.First, moving[i].Run.Count, data);
    moving[i] = moving[--movingRuns];
    return status;
}

static int Queue(ULONG block, ULONG count, ULONG64 value)
{
    for (ULONG i = 0; i < count; ++i)
        for (ULONG j = 0; j < F2_BLOCK / sizeof(ULONG64); ++j) page[i][j] = value + i;
    int code = block < LOGS_END ? F2QueueWrites(&volume, block, count, (const uint8_t *)page) :
        F2QueuePlaces(&volume, block, count, (const uint8_t *)page);
    for (ULONG i = 0; code == F2_OK && i < count; ++i) truth[block + i] = value + i;
    return code;
}

/* As the driver's F2ReadDevice does it. */
static void Shows(ULONG block, ULONG count)
{
    memset(page, 0xEE, sizeof(page));
    if (!F2PatchBlocks(&volume, &volume.Out.Waiting, block, count, (uint8_t *)page)) {
        memcpy(page, platter[block], (size_t)count * F2_BLOCK);
        (void)F2PatchBlocks(&volume, &volume.Out.Waiting, block, count, (uint8_t *)page);
    }
    for (ULONG i = 0; i < count; ++i)
        for (ULONG j = 0; j < F2_BLOCK / sizeof(ULONG64); ++j) Check(page[i][j] == truth[block + i]);
    Check(count == F2_WRITE_BLOCKS || page[count][0] == 0xEEEEEEEEEEEEEEEE);
}

static void PendingWrites(void)
{
    Check(!F2PatchBlocks(&volume, &volume.Out.Waiting, 0, 1, (uint8_t *)page)); /* A volume that is only for reading. */
    Check(F2PrepareWrites(&volume) && !F2HasPlaces(&volume));
    /* One block at a time, but whole runs reach the disk, and the next one grows
     * meanwhile. */
    for (ULONG i = 0; i < 1024; ++i) Check(Queue(i, 1, 1 + i) == F2_OK);
    Check(movingRuns == 3 && !sentRuns);
    Shows(200, 200);
    Shows(700, 200);
    Shows(1000, 200);
    Check(F2SendWrites(&volume) == F2_OK && !movingRuns && sentRuns == 4 && sentBlocks == 1024);
    Check(!F2PatchBlocks(&volume, &volume.Out.Waiting, 1000, 1, (uint8_t *)page) && F2SendWrites(&volume) == F2_OK && sentRuns == 4);
    /* A folder block that changes with every new file does not break the
     * run of their contents. */
    for (ULONG i = 0; i < 250; ++i) Check(Queue(1100, 1, 5000 + i) == F2_OK && Queue(2 * i, 2, 7000 + 2 * i) == F2_OK);
    Check(movingRuns == 1 && sentRuns == 4);
    Shows(200, 200);
    Shows(400, 200);
    Shows(1100, 1);
    Check(F2SendWrites(&volume) == F2_OK && sentRuns == 7 && platter[1100][0] == 5249);

    /* Without a free buffer, the one that was sent first is next. */
    sentRuns = 0;
    for (ULONG i = 0; i < 1100; ++i) Check(Queue(i, 1, 20000 + i) == F2_OK);
    Check(movingRuns == F2_WRITE_BUFFERS - 1 && sentRuns == 1 && platter[255][0] == 20255 && platter[256][0] != 20256);
    Shows(0, 256);
    Shows(200, 256);
    Shows(900, 256);
    /* A block on its way changes once more. The disk gets it twice, in order. */
    Check(Queue(600, 2, 30000) == F2_OK && sentRuns == 2 && platter[600][0] == 20600);
    Shows(500, 256);
    Check(F2SendWrites(&volume) == F2_OK && !movingRuns && sentRuns == 6 && platter[601][0] == 30001 && platter[602][0] == 20602);
    /* The same without memory for the requests. */
    noRequest = TRUE;
    for (ULONG i = 0; i < 1100; ++i) Check(Queue(i, 1, 40000 + i) == F2_OK);
    Check(!movingRuns && sentRuns == 7 && Queue(600, 2, 50000) == F2_OK);
    Shows(500, 256);
    Check(F2SendWrites(&volume) == F2_OK && sentRuns == 12 && platter[601][0] == 50001 && platter[1099][0] == 41099);
    noRequest = FALSE;
    /* An error shows up later. Nobody may leave a request behind. */
    for (ULONG i = 0; i < 600; ++i) Check(Queue(i, 1, 60000 + i) == F2_OK);
    Check(movingRuns == 2);
    sendStatus = STATUS_DEVICE_DATA_ERROR;
    Check(Queue(5, 1, 1) == F2_IO && volume.Out.Failed && movingRuns == 1 && Queue(700, 1, 1) == F2_IO);
    Shows(0, 256);
    Shows(400, 200);
    Check(F2SendWrites(&volume) == F2_IO && !movingRuns);
    Shows(100, 256);
    F2DropWrites(&volume);
    volume.Out.Failed = FALSE;
    sendStatus = STATUS_SUCCESS;
    for (ULONG i = 0; i < 600; ++i) Check(Queue(i, 1, 70000 + i) == F2_OK);
    F2DropWrites(&volume);
    Check(!movingRuns && !F2PatchBlocks(&volume, &volume.Out.Waiting, 599, 1, (uint8_t *)page) && platter[300][0] == 70300 && platter[520][0] == 40520);
    for (ULONG i = 0; i < 600; ++i) truth[i] = platter[i][0];

    /* Without memory nothing is lost. A disk error stops all writes, and
     * the blocks stay until the engine gives up. */
    sendStatus = STATUS_INSUFFICIENT_RESOURCES;
    Check(Queue(600, 3, 9000) == F2_OK && F2SendWrites(&volume) == F2_NO_MEMORY && !volume.Out.Failed);
    Shows(590, 20);
    sendStatus = STATUS_SUCCESS;
    Check(F2SendWrites(&volume) == F2_OK && platter[602][0] == 9002);
    Check(Queue(700, 3, 9100) == F2_OK);
    sendStatus = STATUS_DEVICE_DATA_ERROR;
    Check(F2SendWrites(&volume) == F2_IO && volume.Out.Failed && Queue(703, 1, 1) == F2_IO);
    Shows(690, 20);
    sendStatus = STATUS_SUCCESS;
    Check(F2SendWrites(&volume) == F2_IO && platter[700][0] != 9100);
    F2DropWrites(&volume);
    Check(!F2PatchBlocks(&volume, &volume.Out.Waiting, 700, 1, (uint8_t *)page));
    for (ULONG i = 0; i < 3; ++i) truth[700 + i] = platter[700 + i][0];
    volume.Out.Failed = FALSE;

    /* A reader without Gate still looks at the runs of its beginning after
     * somebody has sent them. */
    F2_WAITING begin;
    Check(Queue(300, 5, 9300) == F2_OK && Queue(900, 2, 9400) == F2_OK && Queue(1300, 2, 9500) == F2_OK);
    begin = volume.Out.Waiting;
    Check(F2SendWrites(&volume) == F2_OK && !F2PatchBlocks(&volume, &volume.Out.Waiting, 300, 5, (uint8_t *)page));
    Check(F2PatchBlocks(&volume, &begin, 300, 5, (uint8_t *)page) && page[0][0] == 9300 && page[4][9] == 9304);
    Check(!F2PatchBlocks(&volume, &begin, 899, 2, (uint8_t *)page) && page[1][0] == 9400);
    Check(!F2PatchBlocks(&volume, &volume.Out.Waiting, 1300, 2, (uint8_t *)page) && platter[1301][0] == 9501);
    Check(F2PatchBlocks(&volume, &begin, 1300, 2, (uint8_t *)page) && page[1][0] == 9501);
    Check(F2HasPlaces(&volume)); /* Nobody has flushed the disk. */
    volume.Out.Unflushed = FALSE;

    /* Blocks that change in place leave the logs alone. Neighbors share a
     * request, and a block that changes again has one only. */
    sentRuns = 0;
    Check(Queue(10, 5, 9600) == F2_OK && !F2HasPlaces(&volume));
    for (ULONG i = 0; i < 20; ++i) Check(Queue(1200 + 3 * i, 2, 9700 + 3 * i) == F2_OK && Queue(1200, 1, 9800 + i) == F2_OK);
    Check(F2HasPlaces(&volume) && !volume.Out.Unflushed && !sentRuns);
    Shows(1190, 100);
    Check(F2SendPlaces(&volume) == F2_OK && sentRuns == 20 && volume.Out.Unflushed && platter[1200][0] == 9819 && platter[10][0] != 9600);
    Check(F2SendPlaces(&volume) == F2_OK && sentRuns == 20);
    Shows(5, 20);
    Check(F2SendWrites(&volume) == F2_OK && sentRuns == 21 && platter[10][0] == 9600);
    /* As many as there is room for, then all go to the disk. */
    for (ULONG i = 0; i < F2_PLACES; ++i) Check(Queue(1201 + 2 * i, 1, 9900 + i) == F2_OK && sentRuns == 21);
    Check(Queue(1201, 1, 9999) == F2_OK && sentRuns == 21 && Queue(1500, 1, 1) == F2_OK && sentRuns == 21 + F2_PLACES);
    Check(Queue(1201, F2_WRITE_BLOCKS, 10000) == F2_OK && sentRuns == 23 + F2_PLACES && volume.Out.Waiting.Count == F2_WRITE_BUFFERS + 1);
    Shows(1201, F2_WRITE_BLOCKS);
    sendStatus = STATUS_INSUFFICIENT_RESOURCES;
    Check(F2SendPlaces(&volume) == F2_NO_MEMORY && !volume.Out.Failed);
    Shows(1190, 200);
    sendStatus = STATUS_DEVICE_DATA_ERROR;
    Check(F2SendPlaces(&volume) == F2_IO && volume.Out.Failed && Queue(1400, 1, 1) == F2_IO && F2SendWrites(&volume) == F2_IO);
    Shows(1190, 200);
    sendStatus = STATUS_SUCCESS;
    F2DropWrites(&volume);
    Check(!F2HasPlaces(&volume));
    volume.Out.Failed = FALSE;
    for (ULONG i = 0; i < PLATTER; ++i) truth[i] = platter[i][0];

    /* Several logs, rewritten blocks and reads of any range in any order. */
    ULONG logs[3] = {0, 400, 800}, seed = 1;
    for (ULONG i = 0; i < 60000; ++i) {
        ULONG kind = RtlRandomEx(&seed) % 16, log = RtlRandomEx(&seed) % 3, count = 1 + RtlRandomEx(&seed) % (kind == 0 ? 60 : 4);
        noRequest = RtlRandomEx(&seed) % 8 == 0;
        if (kind < 10) {
            if (logs[log] + count > LOGS_END) logs[log] = 0;
            Check(Queue(logs[log], count, 100000 + 100ull * i) == F2_OK);
            logs[log] += count;
        } else if (kind < 13) {
            ULONG block = logs[log] > 300 ? logs[log] - 1 - RtlRandomEx(&seed) % 300 : 0;
            if (RtlRandomEx(&seed) % 2) block = LOGS_END + RtlRandomEx(&seed) % (PLATTER - LOGS_END);
            Check(Queue(block, min(count, (block < LOGS_END ? LOGS_END : PLATTER) - block), 100000 + 100ull * i) == F2_OK);
        } else if (kind < 15) {
            count = 1 + RtlRandomEx(&seed) % F2_WRITE_BLOCKS;
            Shows(RtlRandomEx(&seed) % (PLATTER - count + 1), count);
        } else if (RtlRandomEx(&seed) % 20 == 0) {
            Check(F2SendWrites(&volume) == F2_OK);
            for (ULONG j = 0; j < PLATTER; ++j) Check(platter[j][0] == truth[j] && platter[j][F2_BLOCK / sizeof(ULONG64) - 1] == truth[j]);
        }
    }
    F2DropWrites(&volume);
    Check(!movingRuns && mostMoving > F2_WRITE_BUFFERS);
    ExFreePoolWithTag(volume.Out.Data, F2_TAG);
    volume.Out.Data = NULL;
    puts("PASS waiting writes: full runs, two logs, rewritten blocks, changes in place, reads across them, full runs on their way, low memory and disk errors.");
}

int main(void)
{
    static F2_SCRATCH scratch;
    volume.Scratch = &scratch;
    volume.Target = &disk;
    fcb.Node.kind = F2_DIR;
    Names();
    DirectoryFormats();
    Directory();
    DotEntries();
    Sectors();
    Attributes();
    WritableVolume();
    Paths();
    Casefold();
    ExtendedAttributes();
    CachedBlocks();
    SmallFiles();
    KnownNames();
    PendingWrites();
    puts("PASS  WDK query object and NTDLL string routines. UTF-8, name filtering, directory flags, case, pagination, boundary lengths, SEH and file/volume attributes.");
    return 0;
}
