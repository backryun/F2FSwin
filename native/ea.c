/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

#define EA_NAME_LIMIT 254u
#define EA_HEADER FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName)
#define GET_HEADER FIELD_OFFSET(FILE_GET_EA_INFORMATION, EaName)
#define USER_INDEX 1u

typedef struct {
    UCHAR Name[EA_NAME_LIMIT];
    UCHAR Length;
    USHORT ValueLength;
    const UCHAR *Value;
} EA;

typedef struct {
    PUCHAR Buffer;
    ULONG Size, Used, Last;
} EA_OUTPUT;

static ULONG Aligned(ULONG n)
{
    return (n + 3u) & ~3u;
}

/* Windows compares EA names without regard to case. Escape the bytes that
 * cannot round-trip through an uppercase ASCII name, including '~' itself.
 * A long encoding is omitted as a whole so distinct names never coalesce. */
static UCHAR EncodeName(const UCHAR *name, ULONG count, UCHAR *out)
{
    static const UCHAR hex[] = "0123456789ABCDEF";
    ULONG pos = 5;
    RtlCopyMemory(out, "USER.", 5);
    if (!count || count > EA_NAME_LIMIT - pos) return 0;
    for (ULONG i = 0; i < count; ++i) {
        UCHAR c = name[i];
        if (pos == EA_NAME_LIMIT) return 0;
        if (c >= 'a' && c <= 'z') out[pos++] = c - 'a' + 'A';
        else if ((c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') out[pos++] = c;
        else {
            if (pos > EA_NAME_LIMIT - 3) return 0;
            out[pos++] = '~';
            out[pos++] = hex[c >> 4];
            out[pos++] = hex[c & 15];
        }
    }
    return (UCHAR)pos;
}

/* f2_xattrs has already checked every entry, including hidden namespaces.
 * The raw buffer belongs to this volume and is stable under Gate. */
static BOOLEAN NextEa(const UCHAR *raw, ULONG used, PULONG offset, EA *ea)
{
    while (*offset < used) {
        const UCHAR *p = raw + *offset;
        USHORT bytes = (USHORT)(p[2] | (p[3] << 8));
        *offset += Aligned(4u + p[1] + bytes);
        if (p[0] != USER_INDEX) continue;
        ea->Length = EncodeName(p + 4, p[1], ea->Name);
        if (!ea->Length) continue;
        ea->Value = p + 4 + p[1];
        ea->ValueLength = bytes;
        return TRUE;
    }
    return FALSE;
}

static NTSTATUS LoadEa(F2_VCB *v, const F2_NODE *node, PULONG used)
{
    uint32_t bytes = 0;
    *used = 0;
    if (node->unsupported || (!node->xattr_words && !node->xattr_nid) || F2EmptyEa(v, node))
        return STATUS_SUCCESS;
    int code = f2_xattrs(&v->Fs, node, v->Scratch->xattrs, sizeof(v->Scratch->xattrs), &bytes);
    if (code != F2_OK) return F2Status(v, code);
    *used = bytes;
    return STATUS_SUCCESS;
}

NTSTATUS F2EaSize(F2_VCB *v, const F2_NODE *node, PULONG size)
{
    EA ea;
    ULONG used, offset = 0;
    *size = 0;
    NTSTATUS status = LoadEa(v, node, &used);
    if (!NT_SUCCESS(status)) return status;
    while (NextEa(v->Scratch->xattrs, used, &offset, &ea))
        *size += Aligned(EA_HEADER + ea.Length + 1u + ea.ValueLength);
    return STATUS_SUCCESS;
}

/* No partial records. Align each start, leave the last record unpadded,
 * and never read back data from the caller's output buffer. */
static BOOLEAN AppendEa(EA_OUTPUT *out, const UCHAR *name, UCHAR length, const UCHAR *value, USHORT bytes)
{
    ULONG start = Aligned(out->Used);
    ULONG size = EA_HEADER + length + 1u + bytes;
    if (start > out->Size || size > out->Size - start) return FALSE;
    if (out->Used) {
        ULONG delta = start - out->Last;
        RtlCopyMemory(out->Buffer + out->Last, &delta, sizeof(delta));
        RtlZeroMemory(out->Buffer + out->Used, start - out->Used);
    }
    PUCHAR p = out->Buffer + start;
    FILE_FULL_EA_INFORMATION header = {0};
    header.EaNameLength = length;
    header.EaValueLength = bytes;
    RtlCopyMemory(p, &header, EA_HEADER);
    RtlCopyMemory(p + EA_HEADER, name, length);
    p[EA_HEADER + length] = 0;
    if (bytes) RtlCopyMemory(p + EA_HEADER + length + 1, value, bytes);
    out->Last = start;
    out->Used = start + size;
    return TRUE;
}

static PFILE_GET_EA_INFORMATION NextRequest(PFILE_GET_EA_INFORMATION entry)
{
    return entry->NextEntryOffset ?
        (PFILE_GET_EA_INFORMATION)((PUCHAR)entry + entry->NextEntryOffset) : NULL;
}

/* The dispatch path has made a private, aligned copy. Validate the entire
 * request before looking up any names or writing to the caller. */
static NTSTATUS CheckList(PFILE_GET_EA_INFORMATION list, ULONG size)
{
    for (PFILE_GET_EA_INFORMATION p = list; p; p = NextRequest(p)) {
        if (size < GET_HEADER + 1u) return STATUS_EA_LIST_INCONSISTENT;
        ULONG n = p->EaNameLength, bytes = GET_HEADER + n + 1u;
        if (bytes > size || p->EaName[n] != 0) return STATUS_EA_LIST_INCONSISTENT;
        if (!n || n > EA_NAME_LIMIT) return STATUS_INVALID_EA_NAME;
        for (ULONG i = 0; i < n; ++i) {
            UCHAR c = (UCHAR)p->EaName[i];
            if (c < 32) return STATUS_INVALID_EA_NAME;
            switch (c) {
            case '\\': case '/': case ':': case '*': case '?': case '"': case '<': case '>':
            case '|': case ',': case '+': case '=': case '[': case ']': case ';':
                return STATUS_INVALID_EA_NAME;
            }
            if (c >= 'a' && c <= 'z') p->EaName[i] = (CHAR)(c - 'a' + 'A');
        }
        ULONG step = p->NextEntryOffset;
        if (step && (step < bytes || step >= size || (step & 3))) return STATUS_EA_LIST_INCONSISTENT;
        size -= step;
    }
    return STATUS_SUCCESS;
}

/* Match all requested names in one walk of the disk attributes. The
 * 64 KiB request limit and 8 KiB xattr limit let us store 16-bit offsets.
 * A zero bucket denotes an empty chain. Other indices are one-based. */
typedef struct {
    USHORT Request, Next, Value, Bytes;
} EA_MATCH;

typedef struct {
    USHORT Head[256];
    EA_MATCH Matches[ANYSIZE_ARRAY];
} EA_TABLE;

static UCHAR Bucket(const UCHAR *name, UCHAR n)
{
    ULONG hash = 0;
    for (ULONG i = 0; i < n; ++i) hash = hash * 31 + name[i];
    return (UCHAR)hash;
}

static EA_MATCH *FindRequest(EA_TABLE *table, PUCHAR base, const UCHAR *name, UCHAR n)
{
    USHORT i = table->Head[Bucket(name, n)];
    while (i) {
        EA_MATCH *match = &table->Matches[i - 1];
        PFILE_GET_EA_INFORMATION p = (PFILE_GET_EA_INFORMATION)(base + match->Request);
        if (p->EaNameLength == n && RtlEqualMemory(p->EaName, name, n)) return match;
        i = match->Next;
    }
    return NULL;
}

/* Preserve request order and coalesce duplicates. An absent name returns
 * an empty value. Do not touch the caller's buffer on a short named query. */
static NTSTATUS NamedEa(F2_VCB *v, ULONG used, PFILE_GET_EA_INFORMATION list,
                        ULONG listSize, BOOLEAN single, EA_OUTPUT *out)
{
    /* The shortest valid request takes 7 bytes and rounds up to 8. */
    ULONG slots = single ? 1 : (listSize + 7) / 8;
    EA_TABLE *table = ExAllocatePool2(POOL_FLAG_PAGED, FIELD_OFFSET(EA_TABLE, Matches) +
                                      slots * sizeof(EA_MATCH), F2_TAG);
    if (!table) return STATUS_INSUFFICIENT_RESOURCES;
    PUCHAR base = (PUCHAR)list;
    USHORT count = 0;
    for (PFILE_GET_EA_INFORMATION p = list; p; p = NextRequest(p)) {
        PUCHAR name = (PUCHAR)p->EaName;
        if (FindRequest(table, base, name, p->EaNameLength)) continue;
        UCHAR bucket = Bucket(name, p->EaNameLength);
        EA_MATCH *match = &table->Matches[count];
        match->Request = (USHORT)((PUCHAR)p - base);
        match->Next = table->Head[bucket];
        table->Head[bucket] = ++count;
        if (single) break;
    }

    EA ea;
    ULONG offset = 0;
    while (NextEa(v->Scratch->xattrs, used, &offset, &ea)) {
        EA_MATCH *match = FindRequest(table, base, ea.Name, ea.Length);
        if (match) {
            match->Value = (USHORT)(ea.Value - v->Scratch->xattrs);
            match->Bytes = ea.ValueLength;
        }
    }

    ULONG required = 0;
    for (USHORT i = 0; i < count; ++i) {
        EA_MATCH *match = &table->Matches[i];
        PFILE_GET_EA_INFORMATION p = (PFILE_GET_EA_INFORMATION)(base + match->Request);
        required = Aligned(required) + EA_HEADER + p->EaNameLength + 1u + match->Bytes;
    }
    NTSTATUS status = STATUS_BUFFER_OVERFLOW;
    if (required <= out->Size) {
        status = STATUS_SUCCESS;
        for (USHORT i = 0; i < count; ++i) {
            EA_MATCH *match = &table->Matches[i];
            PFILE_GET_EA_INFORMATION p = (PFILE_GET_EA_INFORMATION)(base + match->Request);
            if (!AppendEa(out, (PUCHAR)p->EaName, p->EaNameLength, v->Scratch->xattrs + match->Value, match->Bytes)) {
                status = STATUS_BUFFER_OVERFLOW;
                break;
            }
        }
    }
    ExFreePoolWithTag(table, F2_TAG);
    return status;
}

NTSTATUS F2QueryEa(F2_VCB *v, F2_CCB *ccb, UCHAR flags, ULONG index,
                   PFILE_GET_EA_INFORMATION list, ULONG listSize, PVOID buffer, ULONG size, PULONG_PTR written)
{
    *written = 0;
    if (ccb->Volume || !ccb->Fcb) return STATUS_INVALID_PARAMETER;
    if (!FlagOn(ccb->Access, FILE_READ_EA | GENERIC_READ)) return STATUS_ACCESS_DENIED;
    if (!buffer || !size) return STATUS_BUFFER_TOO_SMALL;
    if (listSize) {
        if (!list || listSize > 65536) return STATUS_EA_LIST_INCONSISTENT;
        NTSTATUS check = CheckList(list, listSize);
        if (!NT_SUCCESS(check)) return check;
    }

    EA_OUTPUT out = {buffer, size, 0, 0};
    BOOLEAN single = BooleanFlagOn(flags, SL_RETURN_SINGLE_ENTRY);
    ULONG used;
    NTSTATUS status = LoadEa(v, &ccb->Fcb->Node, &used);
    if (!NT_SUCCESS(status)) return status;
    if (listSize) {
        status = NamedEa(v, used, list, listSize, single, &out);
        if (NT_SUCCESS(status)) *written = out.Used;
        return status;
    }

    BOOLEAN indexed = BooleanFlagOn(flags, SL_INDEX_SPECIFIED);
    ULONG skip = FlagOn(flags, SL_RESTART_SCAN) ? 0 : ccb->EaCursor;
    if (indexed) {
        if (!index) return STATUS_NONEXISTENT_EA_ENTRY;
        skip = index - 1;
    }
    ULONG offset = 0, visible = 0;
    EA ea;
    while (NextEa(v->Scratch->xattrs, used, &offset, &ea)) {
        if (visible++ < skip) continue;
        if (!AppendEa(&out, ea.Name, ea.Length, ea.Value, ea.ValueLength))
            return out.Used ? STATUS_BUFFER_OVERFLOW : STATUS_BUFFER_TOO_SMALL;
        *written = out.Used;
        ccb->EaCursor = visible;
        if (single) break;
    }
    if (out.Used) return STATUS_SUCCESS;
    if (indexed && (!visible || skip > visible)) return STATUS_NONEXISTENT_EA_ENTRY;
    return visible ? STATUS_NO_MORE_EAS : STATUS_NO_EAS_ON_FILE;
}
