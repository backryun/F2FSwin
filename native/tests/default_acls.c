/* SPDX-License-Identifier: GPL-3.0-only */
/* Run only on a fresh test image in the Linux guest. Creates files in folders
 * with several default access control lists, and changes their permissions. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

enum { USER_OBJ = 1, USER = 2, GROUP_OBJ = 4, GROUP = 8, MASK = 16, OTHER = 32 };

/* As in setxattr(2) calls, which is not what the disk has. */
struct entry { uint16_t tag, permissions; uint32_t id; };

static const struct entry lists[][8] = {
    { {USER_OBJ, 7, -1}, {GROUP_OBJ, 5, -1}, {OTHER, 0, -1} },
    { {USER_OBJ, 7, -1}, {USER, 6, 1001}, {GROUP_OBJ, 5, -1}, {MASK, 7, -1}, {OTHER, 4, -1} },
    { {USER_OBJ, 6, -1}, {GROUP_OBJ, 6, -1}, {GROUP, 4, 5}, {GROUP, 7, 70000}, {MASK, 4, -1}, {OTHER, 0, -1} },
    { {USER_OBJ, 5, -1}, {USER, 7, 1000}, {USER, 7, 1001}, {GROUP_OBJ, 0, -1}, {MASK, 2, -1}, {OTHER, 7, -1} },
};

static int set_list(const char *path, int number)
{
    struct { uint32_t version; struct entry entries[40]; } value = { .version = 2 };
    int count = 0;
    if (number < (int)(sizeof(lists) / sizeof(lists[0]))) {
        for (; count < 8 && lists[number][count].tag; ++count) value.entries[count] = lists[number][count];
    } else { /* Too long for the inode. */
        value.entries[count++] = (struct entry){USER_OBJ, 7, -1};
        for (; count <= 34; ++count) value.entries[count] = (struct entry){USER, count % 8, 2000 + count};
        value.entries[count++] = (struct entry){GROUP_OBJ, 5, -1};
        value.entries[count++] = (struct entry){MASK, 7, -1};
        value.entries[count++] = (struct entry){OTHER, 5, -1};
    }
    return setxattr(path, "system.posix_acl_default", &value, 4 + 8 * count, 0);
}

static int make(const char *folder, const char *name, int mode, int changed)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    if (S_ISDIR(mode)) return mkdir(path, mode & 07777);
    int file = open(path, O_CREAT | O_EXCL | O_WRONLY, mode & 07777);
    if (file < 0 || (changed && fchmod(file, changed))) return -1;
    return close(file);
}

int main(void)
{
    umask(022);
    for (int i = 0; i < 5; ++i) {
        char folder[16];
        snprintf(folder, sizeof(folder), "list%d", i);
        if (mkdir(folder, 0755) || set_list(folder, i) || (i == 1 && (chown(folder, 1000, 100) || chmod(folder, 02775))) ||
            make(folder, "644", 0666, 0) || make(folder, "444", 0444, 0) || make(folder, "folder", S_IFDIR | 0777, 0) ||
            make(folder, "644 to 444", 0666, 0444) || make(folder, "644 to 755", 0666, 0755) ||
            make(folder, "644 to 620", 0666, 0620)) {
            perror(folder);
            return 1;
        }
    }
    return 0;
}
