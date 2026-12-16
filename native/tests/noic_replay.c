/* SPDX-License-Identifier: GPL-3.0-only */
/* Run in the Linux fixture guest, in the root of an empty F2FS volume. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

static int check_file(const char *name, int create, int replay, long block,
                      off_t offset, const char *text)
{
    if (!text) return access(name, F_OK) == -1 && errno == ENOENT ? 0 : -1;
    int flags = O_WRONLY | (!replay || !strcmp(name, "new.bin") ? O_CREAT | O_EXCL : 0);
    int fd = open(name, create ? flags : O_RDONLY, 0644);
    if (fd < 0) return -1;
    off_t end = offset + (off_t)strlen(text);
    if (create) {
        if (pwrite(fd, text, strlen(text), offset) != (ssize_t)strlen(text)) return -1;
        if (replay && fsync(fd)) return -1;
    } else {
        struct stat st;
        if (fstat(fd, &st) || st.st_size != end) return -1;
        for (off_t pos = 0; pos < end; pos += block) {
            char actual[16384], expected[16384] = {0};
            size_t n = end - pos > block ? block : (size_t)(end - pos);
            if (pos == offset) memcpy(expected, text, strlen(text));
            if (pos == 0 && offset && !strcmp(name, "grow.bin")) memcpy(expected, "start\n", 6);
            if (read(fd, actual, n) != (ssize_t)n || memcmp(actual, expected, n)) return -1;
        }
    }
    return close(fd);
}

static int files(int create, int replay, long b)
{
    /* Slot 2 of a legacy inode overlaps the optional checksum field.
     * The final sparse extent of new.bin needs a direct node. */
    return check_file("tiny.txt", create, replay, b, 0, replay ? "after!\n" : "before\n") ||
           check_file("grow.bin", create, replay, b, replay ? b * 2 : 0, replay ? "end\n" : "start\n") ||
           check_file("new.bin", create, replay, b, (b / 4 + 1) * b, replay ? "new\n" : NULL);
}

int main(int argc, char **argv)
{
    struct statfs info;
    if (argc != 2 || statfs(".", &info) || info.f_type != 0xf2f52010 ||
        (info.f_bsize != 4096 && info.f_bsize != 16384)) return 2;
    long b = info.f_bsize;
    if (!strcmp(argv[1], "create")) {
        int fd = open(".", O_RDONLY | O_DIRECTORY);
        if (fd < 0 || files(1, 0, b) || syncfs(fd) || close(fd) || files(1, 1, b)) {
            perror("create replay files");
            return 1;
        }
    } else {
        int replay = !strcmp(argv[1], "replay");
        if (!replay && strcmp(argv[1], "checkpoint")) return 2;
        if (files(0, replay, b)) {
            perror("verify replay files");
            return 1;
        }
        printf("Verified %s noic files\n", argv[1]);
    }
    return 0;
}
