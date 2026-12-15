/* SPDX-License-Identifier: GPL-3.0-only */
/* Linux fixture helper for a disposable QEMU guest. Each iteration leaves
 * a distinct unlinked inode alive until the guest resets. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/vfs.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct statfs info;
    if (argc != 2 || statfs(".", &info) || info.f_type != 0xf2f52010 ||
        (info.f_bsize != 4096 && info.f_bsize != 16384))
        return 2;
    unsigned count = info.f_bsize == 4096 ? 2041 : 4093;
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit))
        return 3;
    limit.rlim_cur = count + 8;
    if (limit.rlim_max < limit.rlim_cur)
        limit.rlim_max = limit.rlim_cur;
    if (setrlimit(RLIMIT_NOFILE, &limit)) {
        perror("setrlimit");
        return 4;
    }
    for (unsigned i = 0; i < count; ++i) {
        int fd = open("unlinked.tmp", O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || write(fd, &i, sizeof(i)) != sizeof(i) || unlink("unlinked.tmp")) {
            perror("hold orphan");
            return 1;
        }
    }
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    if (dir < 0 || syncfs(dir)) {
        perror("syncfs");
        return 1;
    }
    printf("Held %u unlinked files at checkpoint\n", count);
    fflush(stdout);
    /* Replace the helper with the guest shell, retaining the file descriptors. */
    execl(argv[1], argv[1], "sh", "/after-sync", (char *)NULL);
    perror("exec busybox");
    return 1;
}
