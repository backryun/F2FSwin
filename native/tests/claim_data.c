/* SPDX-License-Identifier: GPL-3.0-only */
/* Populate a disposable Linux image, leaving fsynced data after syncfs. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/vfs.h>
#include <unistd.h>

static int fill(int fd, unsigned size, unsigned first, unsigned count)
{
    char data[16384];
    for (unsigned i = 0; i < count; ++i) {
        unsigned id = first + i;
        memset(data, 'A' + id % 26, size);
        if (snprintf(data, size, "%08u", id) != 8 ||
            pwrite(fd, data, size, (off_t)i * size) != (ssize_t)size)
            return -1;
    }
    return fsync(fd);
}

int main(void)
{
    struct statfs info;
    if (statfs(".", &info) || info.f_type != 0xf2f52010 ||
        (info.f_bsize != 4096 && info.f_bsize != 16384))
        return 2;
    unsigned size = (unsigned)info.f_bsize;
    int keep = open("keep.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    int bulk = open("bulk.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    if (keep < 0 || bulk < 0 || fill(keep, size, 9000, 2) ||
        fill(bulk, size, 8000, 1) || syncfs(bulk)) {
        perror("checkpoint");
        return 1;
    }
    if (fill(bulk, size, 0, 6145)) {
        perror("bulk");
        return 1;
    }
    int tail = open("tail.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    if (tail < 0 || fill(tail, size, 7000, 2)) {
        perror("tail");
        return 1;
    }
    return 0;
}
