/* SPDX-License-Identifier: GPL-3.0-only */
/* Run only on a fresh test image in the Linux guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/vfs.h>
#include <sys/xattr.h>
#include <unistd.h>

struct scenario {
    const char *name;
    int before, after;
};

static const struct scenario files[] = {
    {"add.txt", 0, 1}, {"update.txt", 2, 3}, {"remove.txt", 4, 0},
    {"shrink.txt", 5, 6}, {"stable.txt", 7, 7}, {"new.txt", -1, 8},
    {"drop.txt", 0, 0}, {"replace.txt", 10, 11}
};

static int attributes(int fd, int seed, int write_mode, int previous)
{
    unsigned char value[3072], actual[3072];
    size_t length = seed == 6 ? 17 : sizeof(value);
    for (size_t i = 0; i < length; ++i) value[i] = (unsigned char)(seed + i * 29);
    if (write_mode) {
        if (previous < 0 && fsetxattr(fd, "user.note", "keep", 4, XATTR_CREATE)) return -1;
        if (seed == previous) return 0;
        if (!seed) return previous > 0 ? fremovexattr(fd, "user.span") : 0;
        return fsetxattr(fd, "user.span", value, length, previous > 0 ? XATTR_REPLACE : XATTR_CREATE);
    }
    if (fgetxattr(fd, "user.note", actual, sizeof(actual)) != 4 || memcmp(actual, "keep", 4)) return -1;
    ssize_t n = fgetxattr(fd, "user.span", actual, sizeof(actual));
    if (!seed) return n == -1 && errno == ENODATA ? 0 : -1;
    return n == (ssize_t)length && !memcmp(actual, value, length) ? 0 : -1;
}

static int run(int create, int replay)
{
    struct statfs info;
    if (statfs(".", &info) || info.f_type != 0xf2f52010) return -1;
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        const struct scenario *s = &files[i];
        int seed = replay ? s->after : s->before;
        if (seed < 0) {
            if (access(s->name, F_OK) != -1 || errno != ENOENT) return -1;
            continue;
        }
        int previous = replay ? s->before : -1;
        int flags = create ? O_WRONLY | (previous < 0 ? O_CREAT | O_EXCL : 0) : O_RDONLY;
        int fd = open(s->name, flags, 0644);
        if (fd < 0) return -1;
        const char *body = replay ? "after!\n" : "before\n";
        char buffer[16];
        if (create) {
            if (replay && seed == 3 && (attributes(fd, 9, 1, previous) || fsync(fd))) return -1;
            /* Supersede an already fsynced external node with a deletion.
             * In the second case allocate another node after the deletion. */
            if (replay && ((!seed && !previous) || seed == 11)) {
                if (attributes(fd, 12, 1, previous) || fsync(fd)) return -1;
                previous = 12;
                if (seed == 11) {
                    if (attributes(fd, 0, 1, previous) || fsync(fd)) return -1;
                    previous = 0;
                }
            }
            if (write(fd, body, 7) != 7) return -1;
        } else if (read(fd, buffer, sizeof(buffer)) != 7 || memcmp(body, buffer, 7)) return -1;
        if (attributes(fd, seed, create, previous) || (create && replay && fsync(fd)) || close(fd)) {
            fprintf(stderr, "failed %s seed %d\n", s->name, seed);
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "create")) {
        int fd = open(".", O_RDONLY | O_DIRECTORY);
        if (fd < 0 || run(1, 0) || syncfs(fd) || close(fd) || run(1, 1)) {
            perror("write xattrs");
            return 1;
        }
    } else {
        int replay = !strcmp(argv[1], "replay");
        if (!replay && strcmp(argv[1], "checkpoint")) return 2;
        if (run(0, replay)) {
            perror("read xattrs");
            return 1;
        }
        printf("Verified %s xattrs\n", argv[1]);
    }
    return 0;
}
