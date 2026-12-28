/* SPDX-License-Identifier: GPL-3.0-only */
/* With the quota feature, a volume counts the blocks and inodes of each user,
 * group and project in a hidden file per kind. The file has a header, a tree
 * of 1 KiB blocks that the number leads through, eight bits at a time, and
 * below that blocks with the entries.
 *
 * Only a commit changes these files. It compares what the changed inodes count
 * for with what they did at the last one, so both always agree. Their entries
 * are located before the first change to an inode, because the commit must
 * have room for them. If an entry is missing or anything else does not fit,
 * the checkpoint says that the quotas are wrong. Linux then does not use
 * them until fsck.f2fs has counted again. */

#define QUOTA_BLOCK 1024u
#define QUOTA_ENTRIES 14u
#define QUOTA_ENTRY_SIZE 72u
#define QUOTA_ENTRY_START 16u

static F2_ACCOUNT *find_account(const F2_WRITER *w, uint32_t kind, uint32_t id)
{
    for (uint32_t i = 0; i < w->account_count; ++i)
        if (w->account[i].kind == kind && w->account[i].id == id) return &w->account[i];
    return NULL;
}

static int is_zero(const uint8_t *p, uint32_t bytes)
{
    while (bytes && !p[bytes - 1]) --bytes;
    return !bytes;
}

/* Read the page of a quota file that holds this byte. If that is not possible,
 * the quotas are lost, but nobody has to stop writing files. */
static int read_quotas(F2_WRITER *w, const F2_NODE *node, uint64_t at)
{
    uint32_t size = w->v->block_size, done = 0;
    at -= at % size;
    if (at >= node->size) return F2_BAD;
    uint32_t bytes = node->size - at < size ? (uint32_t)(node->size - at) : size;
    memset(w->quotas, 0, size);
    int status = f2_read(w->v, node, at, w->quotas, bytes, &done);
    return status == F2_IO || (status == F2_OK && done != bytes) ? F2_BAD : status;
}

static int open_quotas(F2_WRITER *w, uint32_t kind, F2_NODE *node)
{
    int status = f2_inode(w->v, w->v->quota_ino[kind], node);
    if (status != F2_OK) return status == F2_IO ? F2_BAD : status;
    return node->kind != F2_FILE || node->inline_data || node->unsupported || node->verity || node->cluster_pages ?
        F2_UNSUPPORTED : F2_OK;
}

static int locate_entry(F2_WRITER *w, F2_ACCOUNT *account)
{
    static const uint32_t magic[QUOTA_KINDS] = { 0xd9c01f11u, 0xd9c01927u, 0xd9c03f14u };
    uint32_t size = w->v->block_size, block = 1;
    F2_NODE node;
    int status = open_quotas(w, account->kind, &node);
    if (status == F2_OK) status = read_quotas(w, &node, 0);
    if (status == F2_OK && (le32(w->quotas) != magic[account->kind] || le32(w->quotas + 4) != 1)) status = F2_UNSUPPORTED;
    for (uint32_t shift = 32; status == F2_OK && shift; shift -= 8) {
        uint64_t at = (uint64_t)block * QUOTA_BLOCK + 4 * (account->id >> (shift - 8) & 255);
        status = read_quotas(w, &node, at);
        block = le32(w->quotas + at % size);
        if (status == F2_OK && !block) status = F2_END;
    }
    uint64_t at = (uint64_t)block * QUOTA_BLOCK + QUOTA_ENTRY_START;
    if (status == F2_OK) status = read_quotas(w, &node, at);
    for (uint32_t i = 0; status == F2_OK && i < QUOTA_ENTRIES; ++i, at += QUOTA_ENTRY_SIZE) {
        const uint8_t *entry = w->quotas + at % size;
        if (le32(entry) != account->id || is_zero(entry, QUOTA_ENTRY_SIZE)) continue;
        account->at = at;
        return F2_OK;
    }
    return status == F2_OK ? F2_END : status;
}

/* From now on, the commit has room for a change to this entry: its page, the
 * inode and maybe another node of the file. */
static int expect_change(F2_WRITER *w, uint32_t kind, uint32_t id)
{
    F2_ACCOUNT *account = find_account(w, kind, id);
    if (!account) {
        if (w->account_count == w->account_capacity) {
            uint32_t capacity = w->account_capacity ? w->account_capacity * 2 : 8;
            F2_ACCOUNT *grown = capacity > UINT32_MAX / sizeof(*grown) ? NULL :
                w->ops.allocate(w->ops.context, capacity * (uint32_t)sizeof(*grown));
            if (!grown) return F2_NO_MEMORY;
            if (w->account) {
                memcpy(grown, w->account, w->account_count * sizeof(*grown));
                w->ops.release(w->ops.context, w->account);
            }
            w->account = grown;
            w->account_capacity = capacity;
        }
        account = &w->account[w->account_count];
        memset(account, 0, sizeof(*account));
        account->kind = kind;
        account->id = id;
        int status = locate_entry(w, account);
        if (status != F2_OK) return status;
        ++w->account_count;
    }
    if (account->expected) return F2_OK;
    account->expected = 1;
    for (uint32_t i = 0; i < w->account_count; ++i) {
        const F2_ACCOUNT *other = &w->account[i];
        if (other != account && other->expected && other->kind == kind &&
            other->at / w->v->block_size == account->at / w->v->block_size) return F2_OK;
    }
    for (unsigned i = 0; i < LOGS; ++i) w->pending[i] += quota_step[i];
    return F2_OK;
}

/* Before an inode changes, or once a new one has its owners. This can replace
 * all pages in the scratch buffers. */
static int expect_owners(F2_WRITER *w, const uint32_t owner[QUOTA_KINDS])
{
    for (uint32_t kind = 0; kind < QUOTA_KINDS && has_quotas(w); ++kind) {
        if (!w->v->quota_ino[kind]) continue;
        int status = expect_change(w, kind, owner[kind]);
        if (status == F2_IO || status == F2_NO_MEMORY) return status;
        if (status != F2_OK) w->quota_lost = 1;
    }
    return F2_OK;
}

static void charge(F2_WRITER *w, const uint32_t owner[QUOTA_KINDS], int64_t blocks, int inodes)
{
    for (uint32_t kind = 0; kind < QUOTA_KINDS; ++kind) {
        if (!w->v->quota_ino[kind]) continue;
        F2_ACCOUNT *account = find_account(w, kind, owner[kind]);
        if (!account) {
            w->quota_lost = 1;
            return;
        }
        account->blocks += blocks;
        account->inodes += inodes;
    }
}

static int change_entry(const F2_VOLUME *v, const F2_ACCOUNT *account, uint8_t *p)
{
    uint64_t inodes = le64(p + 24) + (uint64_t)account->inodes;
    uint64_t bytes = le64(p + 48) + (uint64_t)account->blocks * v->block_size;
    if (le32(p) != account->id || le64(p + 24) > INT64_MAX || le64(p + 48) > INT64_MAX ||
        inodes > INT64_MAX || bytes > INT64_MAX) return F2_BAD;
    put64(p + 24, inodes);
    put64(p + 48, bytes);
    /* Whoever was above a soft limit had some time left. That ends with it. */
    if (inodes <= le64(p + 16)) put64(p + 64, 0);
    if (bytes / QUOTA_BLOCK <= le64(p + 40)) put64(p + 56, 0);
    /* All zero would be a free entry. Number 0 needs something else in it. */
    if (is_zero(p, QUOTA_ENTRY_SIZE)) put64(p + 64, 1);
    return F2_OK;
}

/* Write the page of this account, with all others in it. */
static int store_accounts(F2_WRITER *w, uint32_t first)
{
    uint32_t kind = w->account[first].kind, size = w->v->block_size;
    uint64_t page = w->account[first].at / size;
    uint8_t *inode = NULL;
    F2_NODE node;
    int status = open_quotas(w, kind, &node);
    if (status == F2_OK) status = read_quotas(w, &node, page * size);
    for (uint32_t i = first; status == F2_OK && i < w->account_count; ++i) {
        F2_ACCOUNT *account = &w->account[i];
        if (account->kind != kind || account->at / size != page || (!account->blocks && !account->inodes)) continue;
        status = change_entry(w->v, account, w->quotas + account->at % size);
        account->blocks = account->inodes = 0;
    }
    if (status == F2_OK) status = change_inode(w, node.ino, &inode);
    if (status == F2_OK) status = replace_page(w, &node, page, 0, w->quotas, size);
    if (status == F2_OK) seal_inode(w->v, inode);
    return status;
}

/* The first step of a commit, which then writes the changed nodes of the
 * quota files like any others. */
static int settle_quotas(F2_WRITER *w)
{
    int status = F2_OK;
    for (uint32_t i = 0; has_quotas(w) && i < w->dirty_count; ++i) {
        const F2_DIRTY *node = &w->dirty[i];
        if (node->nid != node->ino) continue;
        uint32_t owner[QUOTA_KINDS] = {0};
        uint64_t blocks = node->page ? le64(node->page + 24) - 1 : 0;
        if (node->page) read_owners(node->page, owner);
        if (node->page && node->block && blocks == node->blocks && !memcmp(owner, node->owner, sizeof(owner))) continue;
        if (node->block) charge(w, node->owner, -(int64_t)node->blocks, -1);
        if (node->page) charge(w, owner, (int64_t)blocks, 1);
    }
    for (uint32_t i = 0; status == F2_OK && has_quotas(w) && i < w->account_count; ++i) {
        if (!w->account[i].blocks && !w->account[i].inodes) continue;
        status = store_accounts(w, i);
        if (status == F2_IO || status == F2_NO_MEMORY) return status;
        if (status != F2_OK) w->quota_lost = 1;
        status = F2_OK;
    }
    for (uint32_t i = 0; i < w->account_count; ++i) {
        w->account[i].expected = 0;
        w->account[i].blocks = w->account[i].inodes = 0;
    }
    return status;
}
