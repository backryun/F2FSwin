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

/* Windows sends some names in the spelling of the program. */
static BOOLEAN CleanName(PUCHAR name, ULONG count)
{
    for (ULONG i = 0; i < count; ++i) {
        UCHAR c = name[i];
        if (c < 32) return FALSE;
        switch (c) {
        case '\\': case '/': case ':': case '*': case '?': case '"': case '<': case '>':
        case '|': case ',': case '+': case '=': case '[': case ']': case ';':
            return FALSE;
        }
        if (c >= 'a' && c <= 'z') name[i] = c - 'a' + 'A';
    }
    return count && count <= EA_NAME_LIMIT;
}

/* The dispatch path has made a private, aligned copy. Validate the entire
 * request before looking up any names or writing to the caller. */
static NTSTATUS CheckList(PFILE_GET_EA_INFORMATION list, ULONG size)
{
    for (PFILE_GET_EA_INFORMATION p = list; p; p = NextRequest(p)) {
        if (size < GET_HEADER + 1u) return STATUS_EA_LIST_INCONSISTENT;
        ULONG n = p->EaNameLength, bytes = GET_HEADER + n + 1u;
        if (bytes > size || p->EaName[n] != 0) return STATUS_EA_LIST_INCONSISTENT;
        if (!CleanName((PUCHAR)p->EaName, n)) return STATUS_INVALID_EA_NAME;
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

static int HexDigit(UCHAR c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* The way back from EncodeName. Only the spelling that a query returns is
 * valid, or a program would not find its own attribute again. */
static UCHAR DecodeName(const UCHAR *name, ULONG count, UCHAR *out)
{
    UCHAR again[EA_NAME_LIMIT];
    ULONG n = 0;
    if (count <= 5 || !RtlEqualMemory(name, "USER.", 5)) return 0;
    for (ULONG i = 5; i < count; ++i) {
        UCHAR c = name[i];
        if (c == '~') {
            int high = count - i > 2 ? HexDigit(name[i + 1]) : -1, low = high < 0 ? -1 : HexDigit(name[i + 2]);
            if (low < 0) return 0;
            c = (UCHAR)(high << 4 | low);
            i += 2;
        } else if (c >= 'A' && c <= 'Z') {
            c = c - 'A' + 'a';
        }
        if (!c) return 0;
        out[n++] = c;
    }
    return EncodeName(out, n, again) == count && RtlEqualMemory(again, name, count) ? (UCHAR)n : 0;
}

/* Take an attribute out of the entries, and add it at the end if it has a
 * value. Linux can have empty ones, but Windows means that it should go. */
static BOOLEAN ReplaceEa(PUCHAR raw, PULONG used, const UCHAR *name, UCHAR length, const UCHAR *value, USHORT bytes)
{
    for (ULONG at = 0, size; at < *used; at += size) {
        size = Aligned(4u + raw[at + 1] + (raw[at + 2] | raw[at + 3] << 8));
        if (raw[at] != USER_INDEX || raw[at + 1] != length || !RtlEqualMemory(raw + at + 4, name, length)) continue;
        RtlMoveMemory(raw + at, raw + at + size, *used - at - size);
        *used -= size;
        break;
    }
    if (!bytes) return TRUE;
    ULONG size = Aligned(4u + length + bytes);
    if (size > F2_XATTR_MAX - *used) return FALSE;
    PUCHAR p = raw + *used;
    RtlZeroMemory(p + size - 4, 4); /* The end is not always used. */
    p[0] = USER_INDEX;
    p[1] = length;
    p[2] = (UCHAR)bytes;
    p[3] = (UCHAR)(bytes >> 8);
    RtlCopyMemory(p + 4, name, length);
    RtlCopyMemory(p + 4 + length, value, bytes);
    *used += size;
    return TRUE;
}

/* Put a list from Windows into the entries. *done ends at the first one that
 * is wrong. Windows keeps attributes of its own in programs, and as on NTFS,
 * a new file does not get those from anybody else. */
static NTSTATUS MergeEa(PUCHAR raw, PULONG used, PVOID list, ULONG left, BOOLEAN create, PULONG_PTR done)
{
    if (!list) return STATUS_EA_LIST_INCONSISTENT;
    for (PUCHAR entry = list;;) {
        PFILE_FULL_EA_INFORMATION p = (PFILE_FULL_EA_INFORMATION)entry;
        UCHAR name[EA_NAME_LIMIT];
        if (left < EA_HEADER + 1u) return STATUS_EA_LIST_INCONSISTENT;
        ULONG n = p->EaNameLength, bytes = EA_HEADER + n + 1u + p->EaValueLength, step = p->NextEntryOffset;
        if (bytes > left || p->EaName[n] || (step && (step < bytes || step >= left || (step & 3))))
            return STATUS_EA_LIST_INCONSISTENT;
        if (!CleanName((PUCHAR)p->EaName, n)) return STATUS_INVALID_EA_NAME;
        if (!create || n <= 8 || !RtlEqualMemory(p->EaName, "$KERNEL.", 8)) {
            UCHAR length = DecodeName((PUCHAR)p->EaName, n, name);
            if (!length) return STATUS_INVALID_EA_NAME;
            if (p->Flags) return STATUS_INVALID_PARAMETER; /* There is no place for them. */
            if (!ReplaceEa(raw, used, name, length, (PUCHAR)p->EaName + n + 1, p->EaValueLength))
                return STATUS_EA_TOO_LARGE;
        }
        if (!step) return STATUS_SUCCESS;
        entry += step;
        left -= step;
        *done += step;
    }
}

/* See f2_set_xattrs. */
static BOOLEAN FitsEa(const F2_VCB *v, const F2_NODE *node, ULONG used)
{
    return used + 28u <= node->xattr_words * 4u + v->Fs.block_size - 24u;
}

/* The attributes for a new file, or for an old one that a program overwrites.
 * On that one, they replace all that Windows can see. Programs that copy files
 * try again without attributes after STATUS_EAS_NOT_SUPPORTED, so use it for
 * everything that this volume cannot keep. */
NTSTATUS F2NewEa(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, const F2_NODE *old, F2_NEW_EA *ea)
{
    ULONG used = 0, length = sp->Parameters.Create.EaLength;
    ULONG_PTR done = 0;
    if (!length) return STATUS_SUCCESS;
    if (FlagOn(sp->Parameters.Create.Options, FILE_NO_EA_KNOWLEDGE)) return STATUS_ACCESS_DENIED;
    NTSTATUS status = old ? LoadEa(v, old, &used) : STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) return status;
    ea->Entries = ExAllocatePool2(POOL_FLAG_PAGED, F2_XATTR_MAX, F2_TAG);
    if (!ea->Entries) return STATUS_INSUFFICIENT_RESOURCES;
    for (ULONG at = 0, size; at < used; at += size) {
        const UCHAR *p = v->Scratch->xattrs + at;
        size = Aligned(4u + p[1] + (p[2] | p[3] << 8));
        if (p[0] == USER_INDEX) continue;
        RtlCopyMemory(ea->Entries + ea->Bytes, p, size);
        ea->Bytes += size;
    }
    status = MergeEa(ea->Entries, &ea->Bytes, irp->AssociatedIrp.SystemBuffer, length, TRUE, &done);
    if (NT_SUCCESS(status) && old && !FitsEa(v, old, ea->Bytes)) status = STATUS_EA_TOO_LARGE;
    return NT_SUCCESS(status) || status == STATUS_EA_LIST_INCONSISTENT ? status : STATUS_EAS_NOT_SUPPORTED;
}

/* Either all changes of a request happen or none. */
NTSTATUS F2SetEa(F2_VCB *v, F2_CCB *ccb, PIO_STACK_LOCATION sp, PVOID list, PULONG_PTR written)
{
    ULONG used;
    if (!v->Writable) return STATUS_MEDIA_WRITE_PROTECTED;
    if (ccb->Volume || !ccb->Fcb) return STATUS_INVALID_PARAMETER;
    if (!FlagOn(ccb->Access, FILE_WRITE_EA)) return STATUS_ACCESS_DENIED;
    if (ccb->Fcb->Gone) return STATUS_FILE_DELETED;
    const F2_NODE *node = &ccb->Fcb->Node;
    if (!list) return STATUS_EA_LIST_INCONSISTENT;
    NTSTATUS status = LoadEa(v, node, &used);
    if (!NT_SUCCESS(status)) return status;
    PUCHAR raw = ExAllocatePool2(POOL_FLAG_PAGED, F2_XATTR_MAX, F2_TAG);
    if (!raw) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(raw, v->Scratch->xattrs, used);
    status = MergeEa(raw, &used, list, sp->Parameters.SetEa.Length, FALSE, written);
    if (NT_SUCCESS(status) && !FitsEa(v, node, used)) status = STATUS_EA_TOO_LARGE;
    if (NT_SUCCESS(status)) {
        *written = 0;
        status = F2StoreEa(v, ccb, sp->FileObject, raw, used);
        ccb->EaCursor = 0;
    }
    ExFreePoolWithTag(raw, F2_TAG);
    return status;
}
