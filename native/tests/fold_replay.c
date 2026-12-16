/* SPDX-License-Identifier: GPL-3.0-only */
/* Run only on the fresh test filesystem in the Linux guest. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

static int folded_dir(const char *path)
{
    if (mkdir(path, 0755)) return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    int flags;
    if (fd < 0 || ioctl(fd, _IOR('f', 1, long), &flags)) return -1;
    flags |= 0x40000000; /* FS_CASEFOLD_FL */
    if (ioctl(fd, _IOW('f', 2, long), &flags)) return -1;
    return close(fd);
}

static int file(const char *name, const char *data, int create, int flush)
{
    int fd = open(name, create ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY, 0644);
    if (fd < 0) return -1;
    char buf[32];
    size_t n = strlen(data);
    if (create) {
        if (write(fd, data, n) != (ssize_t)n || (flush && fsync(fd))) return -1;
    } else if (read(fd, buf, sizeof(buf)) != (ssize_t)n || memcmp(buf, data, n)) return -1;
    return close(fd);
}

static int entries(const char *path, unsigned expected, const char *spelling)
{
    DIR *dir = opendir(path);
    if (!dir) return -1;
    struct dirent *entry;
    unsigned count = 0, matches = 0;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        ++count;
        if (!strcmp(entry->d_name, spelling)) ++matches;
    }
    return closedir(dir) || count != expected || matches != 1;
}

static int run(int create, int replay)
{
    struct statfs info;
    if (statfs(".", &info) || info.f_type != 0xf2f52010) return -1;
    if (create && (folded_dir("small") || folded_dir("many") || mkdir("plain", 0755))) return -1;
    for (unsigned i = 0; i < 512; ++i) {
        char name[80];
        snprintf(name, sizeof(name), "many/Row-%04u-%032u.txt", i, i);
        if (file(name, "row\n", create, 0)) return -1;
    }
    if (file("small/Keep.txt", "keep\n", create, 0) ||
        file("many/File-058145.txt", "original\n", create, 0) ||
        file("plain/Base.txt", "upper\n", create, 0)) return -1;
    if (!replay && file("many/Replace.txt", "before\n", create, 0)) return -1;
    if (create) {
        int fd = open(".", O_DIRECTORY | O_RDONLY);
        if (fd < 0 || syncfs(fd) || close(fd) || unlink("many/Replace.txt")) return -1;
    }
    if ((create || replay) &&
        (file("many/Replace.txt", "after\n", create, 1) ||
         file("small/Stra\u00dfe.txt", "street\n", create, 1) ||
         file("many/\ud55c\uae00.txt", "hangul\n", create, 1) ||
         file("many/CAF\u00c9.txt", "coffee\n", create, 1) ||
         file("many/FILE-062009.txt", "new\n", create, 1) ||
         file("many/File-028019.txt", "alpha\n", create, 1) ||
         file("many/FILE-075349.txt", "beta\n", create, 1) ||
         file("plain/base.txt", "lower\n", create, 1))) return -1;
    if (!create) {
        if (entries("small", replay ? 2 : 1, replay ? "Stra\u00dfe.txt" : "Keep.txt") ||
            entries("many", replay ? 519 : 514, replay ? "CAF\u00c9.txt" : "Replace.txt") ||
            entries("plain", replay ? 2 : 1, "Base.txt")) return -1;
        if (replay && (file("small/STRASSE.TXT", "street\n", 0, 0) ||
                       file("many/\u1112\u1161\u11ab\u1100\u1173\u11af.TXT", "hangul\n", 0, 0) ||
                       file("many/cafe\u0301.TXT", "coffee\n", 0, 0) ||
                       file("many/REPLACE.TXT", "after\n", 0, 0))) return -1;
        puts("Verified folded names");
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "create") && strcmp(argv[1], "checkpoint") &&
                      strcmp(argv[1], "replay"))) return 2;
    if (run(!strcmp(argv[1], "create"), !strcmp(argv[1], "replay"))) {
        perror("casefold fixture");
        return 1;
    }
    return 0;
}
