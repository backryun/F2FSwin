/* SPDX-License-Identifier: GPL-3.0-only */
/* Linux-only fixture helper. Build statically for the test VM's architecture. */
#include <fcntl.h>
#include <linux/f2fs.h>
#include <linux/fsverity.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 5 || (strcmp(argv[1], "enable") && strcmp(argv[1], "measure") &&
                      strcmp(argv[1], "compressed")))
        return 2;
    int fd = open(argv[2], O_RDONLY);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    if (!strcmp(argv[1], "compressed")) {
        struct f2fs_comp_option options;
        __u64 saved;
        if (ioctl(fd, F2FS_IOC_GET_COMPRESS_OPTION, &options) ||
            ioctl(fd, F2FS_IOC_GET_COMPRESS_BLOCKS, &saved)) {
            perror("F2FS compression metadata");
            return 1;
        }
        printf("COMPRESSED %s codec=%u log=%u saved=%llu\n", argv[2],
               options.algorithm, options.log_cluster_size, (unsigned long long)saved);
        if (!saved || options.algorithm != atoi(argv[3]) || options.log_cluster_size != atoi(argv[4]))
            return 1;
        return close(fd) != 0;
    }
    const unsigned char salt[] = {0, 17, 34, 51, 68, 85, 102, 119, 136, 153, 170, 187, 204, 221, 238, 255};
    struct fsverity_enable_arg arg = {
        .version = 1,
        .hash_algorithm = (unsigned)atoi(argv[3]),
        .block_size = (unsigned)atoi(argv[4]),
        .salt_size = sizeof(salt),
        .salt_ptr = (uintptr_t)salt,
    };
    if (!strcmp(argv[1], "enable") && ioctl(fd, FS_IOC_ENABLE_VERITY, &arg)) {
        perror("FS_IOC_ENABLE_VERITY");
        return 1;
    }
    struct fsverity_digest *digest = calloc(1, sizeof(*digest) + 64);
    if (!digest) return 1;
    digest->digest_size = 64;
    if (ioctl(fd, FS_IOC_MEASURE_VERITY, digest)) {
        perror("FS_IOC_MEASURE_VERITY");
        return 1;
    }
    if (digest->digest_size != (arg.hash_algorithm == FS_VERITY_HASH_ALG_SHA256 ? 32 : 64) ||
        digest->digest_algorithm != arg.hash_algorithm)
        return 1;
    printf("MEASURE %s ", argv[2]);
    for (unsigned i = 0; i < digest->digest_size; ++i)
        printf("%02x", digest->digest[i]);
    puts("");
    free(digest);
    return close(fd) != 0;
}
