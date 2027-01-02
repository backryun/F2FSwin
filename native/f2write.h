/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* The write engine of the driver, which also works on image files.
 *
 * Nothing that the last checkpoint refers to is overwritten, except contents on
 * request, see f2_replace. Data and
 * nodes go to free blocks, NAT and SIT blocks to their unused copies, and
 * the new checkpoint replaces the older pack. Until its last block is on
 * the disk, the volume is exactly the one from the previous checkpoint. */
#include "f2core.h"

#define F2_FULL 11 /* A commit can bring space back that was freed before. */
#define F2_EXISTS 12
#define F2_NOT_EMPTY 13

typedef struct {
    /* Synchronous. Blocks are 4 KiB units, like in the read callbacks. */
    int (*write)(void *context, uint64_t block, uint32_t count, const uint8_t *data);
    /* The same for contents that the last checkpoint has in this place. */
    int (*replace)(void *context, uint64_t block, uint32_t count, const uint8_t *data);
    /* Make all earlier writes durable before returning. */
    int (*flush)(void *context);
    void *(*allocate)(void *context, uint32_t bytes);
    void (*release)(void *context, void *memory);
    void *context;
} F2_WRITE_OPS;

typedef struct {
    int64_t seconds; /* Since 1970-01-01 UTC. */
    uint32_t nanoseconds;
} F2_TIME;

typedef struct {
    uint32_t uid, gid;
    uint32_t mode; /* Linux file type and permission bits. */
} F2_OWNER;

typedef struct F2_WRITER F2_WRITER;

/* The volume must be mounted and stay valid until close. It shows every
 * change at once, but an F2_NODE is a snapshot: read it again after a change
 * to that inode and after a commit. The owner serializes both objects and all
 * copies of the volume.
 *
 * If nobody unmounted the volume before, redo must name the current time.
 * Then a first commit saves what the mount found after the last checkpoint,
 * and the caller can free the memory of the recovery. On any error the volume
 * is as it was, for reading. */
int f2_writer_open(F2_VOLUME *v, const F2_WRITE_OPS *ops, const F2_TIME *redo, F2_WRITER **writer);
/* Drops everything since the last commit. Without F2_OK, the volume could
 * not be read any more. */
int f2_writer_close(F2_WRITER *w);
/* Whether an inode changed since the last commit, or anything for zero. */
int f2_is_changed(const F2_WRITER *w, uint32_t ino);
/* Blocks for new data. What f2_promise keeps does not count. */
uint64_t f2_free_blocks(const F2_WRITER *w);
/* What a file of this size still lacks: its holes and the nodes for them.
 * F2_UNSUPPORTED if the engine cannot write to it. */
int f2_missing_blocks(F2_WRITER *w, uint32_t ino, uint64_t size, uint64_t *blocks);
/* Windows can hold contents that nobody could refuse any more. Keep this many
 * blocks for them, so that other requests end with F2_FULL first. Set it to
 * zero while such contents are written. */
void f2_promise(F2_WRITER *w, uint64_t blocks);
/* Counts nodes and data. The difference tells what a request took. */
uint64_t f2_used_blocks(const F2_WRITER *w);
/* Write to a regular file, which grows when the data ends past its size.
 * A gap before the data reads as zero and takes no space. *done counts the
 * bytes accepted before an error. F2_FULL and F2_UNSUPPORTED leave the
 * writer usable. After any other error only close it. */
int f2_write(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data,
             uint32_t length, const F2_TIME *now, uint32_t *done);
/* Write contents where the last checkpoint has the old ones, like most other file
 * systems. Then a flush makes them durable without a commit. F2_UNSUPPORTED, if the
 * file had another size then, or if something there has no block yet or a new one.
 * In that case nothing has changed and f2_write can do it. */
int f2_replace(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data, uint32_t length, const F2_TIME *now);
/* Whether only a commit can make everything durable, except for the times of
 * files that f2_replace changed. */
int f2_needs_commit(const F2_WRITER *w);
/* Set the size of a regular file. New bytes read as zero. All blocks past
 * the smaller of both sizes are freed, preallocated ones as well. After
 * F2_FULL and F2_UNSUPPORTED the size is the old one and the writer usable. */
int f2_resize(F2_WRITER *w, uint32_t ino, uint64_t size, const F2_TIME *now);
/* Set what is not NULL. The creation time is ignored on volumes that do not
 * store it. */
typedef struct {
    const F2_TIME *accessed, *modified, *changed, *created;
    const uint32_t *permissions;
} F2_STATUS;
int f2_set_status(F2_WRITER *w, uint32_t ino, const F2_STATUS *status);
/* Replace all extended attributes of a file or a directory. The entries have
 * the format that f2_xattrs returns. F2_UNSUPPORTED if they are too long: the
 * inode has room for xattr_words, and one more block takes the rest. Eight of
 * these words are not for entries. */
int f2_set_xattrs(F2_WRITER *w, uint32_t ino, const uint8_t *entries, uint32_t bytes, const F2_TIME *now);
/* Names are UTF-8 without a terminator, and parents are the inode numbers
 * of directories. When one of these functions does not return F2_OK, no
 * name has changed. F2_END means that there is no such name. After F2_FULL,
 * F2_EXISTS, F2_NOT_EMPTY and F2_UNSUPPORTED the writer is usable, too.
 *
 * Create an empty regular file or a directory, with extended attributes like
 * those of f2_set_xattrs if there are any. A default access list of the parent
 * decides about the permissions, except that a file without write permission
 * never gets any. */
int f2_create(F2_WRITER *w, uint32_t parent, const uint8_t *name, uint32_t length,
              const F2_OWNER *owner, const uint8_t *entries, uint32_t bytes, const F2_TIME *now, uint32_t *ino);
/* Give a file or a symbolic link one more name. */
int f2_link(F2_WRITER *w, uint32_t ino, uint32_t parent, const uint8_t *name, uint32_t length, const F2_TIME *now);
/* Turn an empty file or directory, as f2_create makes it, into a symbolic
 * link. The target is UTF-8 text with slashes, up to F2_SYMLINK_MAX bytes. */
int f2_make_symlink(F2_WRITER *w, uint32_t parent, const uint8_t *name, uint32_t length,
                    const uint8_t *target, uint32_t bytes, const F2_TIME *now);
/* Remove a name. The last one takes the file along, so nobody may have it
 * open. A directory must be empty. */
int f2_remove(F2_WRITER *w, uint32_t parent, const uint8_t *name, uint32_t length, const F2_TIME *now);
/* Move a file or a directory to another name. An existing file or empty
 * directory of that name is only replaced on request. */
int f2_rename(F2_WRITER *w, uint32_t old_parent, const uint8_t *old_name, uint32_t old_length,
              uint32_t new_parent, const uint8_t *new_name, uint32_t new_length,
              int replace, const F2_TIME *now);
/* Whether few segments are free as a whole, while another is at most half
 * full. New files end up in pieces then. The caller can clean one segment at
 * a time, f2_clean(w, 1), when nobody else needs the disk. That never moves
 * more blocks than it frees. */
int f2_is_worn(const F2_WRITER *w);
/* Whether the same blocks changed so often that from now on they do so in
 * place, each with a small request to the disk. A commit ends that. */
int f2_is_spent(const F2_WRITER *w);
/* Move at least one segment's worth of blocks together, and more until this
 * many have moved. The next commit then has free segments again. F2_FULL
 * means that there is nothing to gain. */
int f2_clean(F2_WRITER *w, uint32_t blocks);
/* Whole segments that became free since the volume was opened, so that the
 * disk can discard them. Returns up to this many adjacent 4 KiB units, or zero
 * after the last ones, and names each segment only once. The next change can
 * already take them, so discard them before that. */
uint32_t f2_take_stale(F2_WRITER *w, uint32_t blocks, uint64_t *first);
/* Name all free segments, also those that were free before. */
void f2_mark_stale(F2_WRITER *w);
/* Up to 32 UTF-16 code units. Durable at once, without a commit. */
int f2_set_label(F2_WRITER *w, const uint16_t *label, uint32_t length);
/* Write a checkpoint, also when nothing has changed. After an error the
 * disk holds the old or the new checkpoint and the writer is unusable. */
int f2_commit(F2_WRITER *w);
