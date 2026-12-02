#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "functionfs.h"
#include "media_linux.h"
#include "scsi.h"
#include "sparse_copy.h"
#include "udf_reclaim.h"

static int error_message(const char *what)
{
    fprintf(stderr, "%s: %s\n", what, strerror(errno ? errno : EIO));
    return 1;
}

static int reclaim_image(const char *path)
{
    int fd = media_lock_image(path, true);
    if (fd < 0) return error_message(path);
    uint64_t bytes;
    struct stat before, after;
    int result = 1;
    if (!media_reclaim_size(path, fd, &bytes)) {
        error_message("Image is not a formatted CD-RW");
        goto out;
    }
    if (fstat(fd, &before) != 0) {
        error_message(path);
        goto out;
    }
    uint64_t punched = 0;
    int rc = udf_reclaim(fd, bytes, &punched);
    if (rc != 0) {
        errno = -rc;
        error_message("UDF space reclamation");
        goto out;
    }
    if (fsync(fd) != 0 || fstat(fd, &after) != 0) {
        error_message(path);
        goto out;
    }
    uint64_t freed = before.st_blocks > after.st_blocks ?
                     (uint64_t)(before.st_blocks - after.st_blocks) * 512 : 0;
    printf("%" PRIu64 "\n", freed);
    result = 0;
out:
    close(fd);
    return result;
}

int main(int argc, char **argv)
{
    if (argc >= 3) {
        const char *command = argv[1];
        const char *path = argv[2];
        if (strcmp(command, "import") == 0 && (argc == 3 || argc == 4)) {
            return sparse_copy_image(path, argc == 4 ? argv[3] : NULL) == 0 ?
                   0 : error_message("Import CD-RW image");
        }
        size_t length = strlen(path);
        if (length < 5 || strcasecmp(path + length - 4, ".cdr") != 0) {
            fprintf(stderr, "Expected a CD-RW .cdr image path\n");
            return 2;
        }
        if (strcmp(command, "create") == 0 && argc == 4) {
            char *end;
            errno = 0;
            uintmax_t bytes = strtoumax(argv[3], &end, 10);
            if (errno || argv[3][0] < '0' || argv[3][0] > '9' || *end ||
                bytes == 0 || bytes > SCSI_MAX_MEDIA_BYTES || bytes % SCSI_SECTOR_SIZE != 0) {
                fprintf(stderr, "Capacity must be a positive multiple of 2048 bytes (maximum %" PRIu64 ")\n",
                        (uint64_t)SCSI_MAX_MEDIA_BYTES);
                return 2;
            }
            return media_create_blank_offline(path, (uint32_t)(bytes / SCSI_SECTOR_SIZE)) ?
                   0 : error_message(path);
        }
        if (strcmp(command, "erase") == 0 && argc == 3)
            return media_blank_offline(path) ? 0 : error_message(path);
        if (strcmp(command, "reclaim") == 0 && argc == 3) return reclaim_image(path);
        if (strcmp(command, "serve") == 0 && argc == 5) {
            if (!media_init() || !media_load(path)) return error_message(path);
            scsi_init();
            int rc = functionfs_serve(argv[3], argv[4]);
            if (media_is_present() && !media_sync()) rc = error_message("Synchronize CD-RW image");
            media_shutdown();
            return rc;
        }
    }
    fprintf(stderr, "Usage: %s create <image.cdr> <bytes> | erase <image.cdr> | reclaim <image.cdr>\n"
                    "       %s import <empty-staging-file> [source-image]\n"
                    "       %s serve <image.cdr> <functionfs-mount> <ready-file>\n", argv[0], argv[0], argv[0]);
    return 2;
}
