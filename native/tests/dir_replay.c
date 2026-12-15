/* SPDX-License-Identifier: GPL-3.0-only */
/* Run only on a fresh F2FS test image in the Linux guest. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

static int file(const char *name, const char *data, int write_mode, int sync)
{
    int fd = open(name, write_mode ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY, 0644);
    if (fd < 0) return -1;
    size_t size = strlen(data);
    char buf[32];
    if (write_mode) {
        if (write(fd, data, size) != (ssize_t)size || (sync && fsync(fd))) return -1;
    } else if (read(fd, buf, sizeof(buf)) != (ssize_t)size || memcmp(buf, data, size)) {
        return -1;
    }
    return close(fd);
}

static int run(int create, int replay)
{
    struct statfs info;
    if (statfs(".", &info) || info.f_type != 0xf2f52010 ||
        (create && mkdir("many", 0755)) || chdir("many")) return -1;
    char name[200], data[32];
    for (unsigned i = 0; i < 10000; ++i) {
        /* Long entries push both block sizes past 256 directory blocks. */
        snprintf(name, sizeof(name), "row-%05u-%0176u.txt", i, i);
        snprintf(data, sizeof(data), "record %05u\n", i);
        if (file(name, data, create, 0)) return -1;
    }
    if (file("file-058145.txt", "original\n", create, 0)) return -1;
    if ((create || !replay) && file("replace.txt", "before\n", create, 0)) return -1;
    if (create) {
        int dir = open(".", O_DIRECTORY | O_RDONLY);
        if (dir < 0 || syncfs(dir) || close(dir) || unlink("replace.txt")) return -1;
    }
    /* One hash collision against the checkpoint and one within the log. */
    if ((create || replay) &&
        (file("replace.txt", "after\n", create, 1) ||
         file("file-062009.txt", "new\n", create, 1) ||
         file("file-028019.txt", "alpha\n", create, 1) ||
         file("file-075349.txt", "beta\n", create, 1))) return -1;
    if (!create) {
        DIR *dir = opendir(".");
        if (!dir) return -1;
        unsigned count = 0;
        struct dirent *e;
        while ((e = readdir(dir)) != NULL)
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) ++count;
        if (closedir(dir) || count != (replay ? 10005u : 10002u)) return -1;
        printf("Verified %u files\n", count);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "create") && strcmp(argv[1], "checkpoint") &&
                      strcmp(argv[1], "replay"))) return 2;
    if (run(!strcmp(argv[1], "create"), !strcmp(argv[1], "replay"))) {
        perror("directory fixture");
        return 1;
    }
    return 0;
}
