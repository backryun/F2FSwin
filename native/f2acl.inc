/* SPDX-License-Identifier: GPL-3.0-only */
/* POSIX access lists. Nobody checks them on Windows, but what the engine
 * creates or changes has to be right for Linux. A list is an attribute
 * without a name. After a version, each entry has a tag and permissions, and
 * those for a certain user or group also have its number. */

#define XATTR_ACL 2u
#define XATTR_DEFAULT_ACL 3u /* Of a folder, for everything new in it. */
#define ACL_VERSION 1u
#define ACL_OWNER 1u
#define ACL_USER 2u
#define ACL_OWNING_GROUP 4u
#define ACL_GROUP 8u
#define ACL_MASK 16u /* The most that users and groups with a number can have. */
#define ACL_OTHER 32u

/* All attributes of a file. Release them if there are any. */
static int load_xattrs(F2_WRITER *w, uint32_t ino, uint8_t **entries, uint32_t *used)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    const uint8_t *inode;
    *entries = NULL;
    *used = 0;
    int status = look_inode(w, ino, &node, &inode);
    if (status != F2_OK || (!node.xattr_nid && (!node.xattr_words ||
        le32(inode + INODE_NIDS(v) - 4 * node.xattr_words) != XATTR_MAGIC))) return status;
    *entries = w->ops.allocate(w->ops.context, F2_XATTR_MAX);
    if (!*entries) return F2_NO_MEMORY;
    status = f2_xattrs(v, &node, *entries, F2_XATTR_MAX, used);
    if (status == F2_OK && *used) return F2_OK;
    w->ops.release(w->ops.context, *entries);
    *entries = NULL;
    return status;
}

static uint8_t *find_acl(uint8_t *entries, uint32_t used, uint8_t kind)
{
    for (uint32_t i = 0; i < used; i += xattr_entry_size(entries + i))
        if (entries[i] == kind && !entries[i + 1]) return entries + i;
    return NULL;
}

/* A list and the permissions of its file say the same about the owner, the
 * others and the group, or the mask if there is one. For a new file, both only
 * keep what the other one has, too. Otherwise the list follows. *more tells
 * whether the list has any other entries. */
static int match_acl(uint8_t *entry, uint32_t *mode, int is_new, int *more)
{
    uint8_t *list = entry + XATTR_ENTRY_HEADER_SIZE, *owner = NULL, *group = NULL, *mask = NULL, *other = NULL;
    uint32_t bytes = le16(entry + 2);
    *more = 0;
    if (bytes < 4 || le32(list) != ACL_VERSION) return F2_UNSUPPORTED;
    for (uint32_t at = 4; at < bytes;) {
        uint32_t tag = bytes - at < 4 ? 0 : le16(list + at);
        uint8_t **place = tag == ACL_OWNER ? &owner : tag == ACL_OWNING_GROUP ? &group :
            tag == ACL_MASK ? &mask : tag == ACL_OTHER ? &other : NULL;
        if (place ? *place != NULL : (tag != ACL_USER && tag != ACL_GROUP) || bytes - at < 8) return F2_UNSUPPORTED;
        if (place) *place = list + at;
        else *more = 1;
        at += place ? 4 : 8;
    }
    if (!owner || !group || !other || (*more && !mask)) return F2_UNSUPPORTED;
    *more |= mask != NULL;
    uint8_t *classes[] = { other, mask ? mask : group, owner };
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t allowed = *mode >> 3 * i & 7;
        if (is_new) allowed &= le16(classes[i] + 2);
        put16(classes[i] + 2, allowed);
        *mode = (*mode & ~(7u << 3 * i)) | allowed << 3 * i;
    }
    return F2_OK;
}

/* A folder with a default list decides about what is new in it, not the
 * caller. Its list then comes before the other attributes. Release *all if it
 * is not NULL. */
static int inherit_acl(F2_WRITER *w, uint32_t parent, uint32_t *mode, const uint8_t *entries, uint32_t *bytes,
                       uint8_t **all)
{
    int directory = (*mode & 0xf000u) == 0x4000u, more;
    uint32_t used, wanted = *mode & 0222u ? *mode | (directory ? 0777u : 0666u) : *mode | 0444u;
    uint8_t *above;
    *all = NULL;
    int status = load_xattrs(w, parent, &above, &used);
    uint8_t *list = above ? find_acl(above, used, XATTR_DEFAULT_ACL) : NULL;
    if (list) {
        uint32_t size = xattr_entry_size(list), at = directory ? size : 0;
        *all = w->ops.allocate(w->ops.context, 2 * size + *bytes);
        status = *all ? F2_OK : F2_NO_MEMORY;
        if (*all) {
            memcpy(*all, list, size);
            memcpy(*all + at, list, size);
            (*all)[at] = XATTR_ACL;
            status = match_acl(*all + at, &wanted, 1, &more);
            if (status == F2_OK && more) at += size;
            if (*bytes) memcpy(*all + at, entries, *bytes);
            *bytes += at;
            *mode = wanted;
        }
    }
    if (above) w->ops.release(w->ops.context, above);
    return status;
}

/* The permissions of a file are about to change. */
static int change_acl(F2_WRITER *w, uint32_t ino, uint32_t mode, const F2_TIME *changed)
{
    uint32_t used;
    uint8_t *entries;
    int more, status = load_xattrs(w, ino, &entries, &used);
    if (!entries) return status;
    uint8_t *list = find_acl(entries, used, XATTR_ACL);
    /* Linux does not use a list that it cannot read either. */
    if (list && match_acl(list, &mode, 0, &more) == F2_OK) status = replace_xattrs(w, ino, entries, used, changed);
    w->ops.release(w->ops.context, entries);
    return status;
}

/* A symbolic link has no lists. F2_NOT_EMPTY if its other attributes do not
 * fit into the inode. */
static int drop_acls(F2_WRITER *w, const F2_NODE *node, const F2_TIME *now)
{
    uint32_t used, kept = 0, size;
    uint8_t *entries;
    int status = load_xattrs(w, node->ino, &entries, &used);
    if (!entries) return status;
    for (uint32_t i = 0; i < used; i += size) {
        size = xattr_entry_size(entries + i);
        if (!entries[i + 1] && (entries[i] == XATTR_ACL || entries[i] == XATTR_DEFAULT_ACL)) continue;
        memmove(entries + kept, entries + i, size);
        kept += size;
    }
    if (kept && XATTR_HEADER_SIZE + kept + 4 > 4 * node->xattr_words) status = F2_NOT_EMPTY;
    else if (kept != used || node->xattr_nid) status = replace_xattrs(w, node->ino, entries, kept, now);
    w->ops.release(w->ops.context, entries);
    return status;
}
