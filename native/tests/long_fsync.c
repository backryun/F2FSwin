/* SPDX-License-Identifier: GPL-3.0-only */
/* Run inside the disposable Linux guest before its forced reset. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/vfs.h>
#include <unistd.h>

static int update(int fd, unsigned step)
{
    char buf[4096];
    memset(buf, 'A' + step % 26, sizeof(buf));
    if (snprintf(buf, sizeof(buf), "%08u", step) != 8)
        return -1;
    return pwrite(fd, buf, sizeof(buf), 0) == sizeof(buf) ? fsync(fd) : -1;
}

int main(void)
{
    struct statfs info;
    if (statfs(".", &info) || info.f_type != 0xf2f52010)
        return 2;
    int a = open("first.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    int b = open("second.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    if (a < 0 || b < 0 || update(a, 0) || update(b, 0) || syncfs(a)) {
        perror("checkpoint");
        return 1;
    }
    for (unsigned i = 1; i <= 1050; ++i) {
        if (update(i % 3 ? a : b, i)) {
            perror("fsync");
            return 1;
        }
    }
    int c = open("added.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
    if (c < 0 || update(c, 1051) || update(c, 1052)) {
        perror("new file");
        return 1;
    }
    return 0;
}
