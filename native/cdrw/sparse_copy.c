#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "sparse_copy.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "scsi.h"

#define ZERO_GRANULE 4096u
#define COPY_CHUNK (256u * 1024u)

static bool valid_size(off_t size)
{
    return size > 0 && (uint64_t)size <= SCSI_MAX_MEDIA_BYTES && size % SCSI_SECTOR_SIZE == 0;
}

static int write_range(int fd, const uint8_t *data, size_t bytes, off_t offset)
{
    while (bytes > 0) {
        ssize_t written = pwrite(fd, data, bytes, offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            if (written == 0) errno = EIO;
            return -1;
        }
        data += written;
        offset += written;
        bytes -= (size_t)written;
    }
    return 0;
}

static int copy_chunk(int out, const uint8_t *data, size_t bytes, off_t offset)
{
    static const uint8_t zero[ZERO_GRANULE];
    size_t run = 0;
    size_t run_start = 0;
    for (size_t i = 0; i < bytes;) {
        size_t count = ZERO_GRANULE - (size_t)((offset + (off_t)i) % ZERO_GRANULE);
        if (count > bytes - i) count = bytes - i;
        if (memcmp(data + i, zero, count) != 0) {
            if (run == 0) run_start = i;
            run += count;
        } else if (run > 0) {
            if (write_range(out, data + run_start, run, offset + (off_t)run_start) < 0) return -1;
            run = 0;
        }
        i += count;
    }
    return run ? write_range(out, data + run_start, run, offset + (off_t)run_start) : 0;
}

static int copy_file(int in, int out, off_t size, uint8_t data[COPY_CHUNK])
{
    bool seek_holes = true;
    off_t offset = 0;
    while (offset < size) {
        off_t end = size;
        if (seek_holes) {
            off_t start = lseek(in, offset, SEEK_DATA);
            if (start < 0 && errno == ENXIO) return 0;
            if (start < 0 && errno != EINVAL && errno != EOPNOTSUPP) return -1;
            if (start >= 0 && start < size) {
                off_t hole = lseek(in, start, SEEK_HOLE);
                if (hole > start) {
                    offset = start;
                    if (hole < end) end = hole;
                } else if (hole < 0 && errno != EINVAL && errno != EOPNOTSUPP) {
                    return -1;
                } else {
                    seek_holes = false;
                }
            } else if (start >= size) {
                return 0;
            } else {
                seek_holes = false;
            }
        }
        while (offset < end) {
            off_t remaining = end - offset;
            size_t want = remaining >= COPY_CHUNK ? COPY_CHUNK : (size_t)remaining;
            ssize_t n = pread(in, data, want, offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                if (n == 0) errno = EIO;
                return -1;
            }
            if (copy_chunk(out, data, (size_t)n, offset) < 0) return -1;
            offset += n;
        }
    }
    return 0;
}

static int copy_stream(int out, off_t *size, uint8_t data[COPY_CHUNK])
{
    while (true) {
        ssize_t n = read(STDIN_FILENO, data, COPY_CHUNK);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? -1 : 0;
        if ((uint64_t)*size + (uint64_t)n > SCSI_MAX_MEDIA_BYTES) {
            errno = EFBIG;
            return -1;
        }
        if (copy_chunk(out, data, (size_t)n, *size) < 0) return -1;
        *size += n;
    }
}

int sparse_copy_image(const char *stage, const char *source)
{
    int out = open(stage, O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (out < 0) return -1;
    int in = -1;
    int result = -1;
    struct stat info;
    if (flock(out, LOCK_EX | LOCK_NB) < 0 || fstat(out, &info) < 0) goto done;
    if (!S_ISREG(info.st_mode) || info.st_size != 0 || info.st_nlink != 1) {
        errno = EINVAL;
        goto done;
    }
    off_t size = 0;
    uint8_t data[COPY_CHUNK];
    if (source) {
        in = open(source, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (in < 0 || flock(in, LOCK_SH | LOCK_NB) < 0 || fstat(in, &info) < 0) goto done;
        if (!S_ISREG(info.st_mode) || !valid_size(info.st_size)) {
            errno = EINVAL;
            goto done;
        }
        size = info.st_size;
        if (copy_file(in, out, size, data) < 0 || fstat(in, &info) < 0) goto done;
        if (info.st_size != size) {
            errno = ESTALE;
            goto done;
        }
    } else if (copy_stream(out, &size, data) < 0) {
        goto done;
    }
    if (!valid_size(size)) {
        errno = EINVAL;
        goto done;
    }
    if (ftruncate(out, size) == 0 && fsync(out) == 0) result = 0;
done:
    {
        int error = errno;
        if (in >= 0) close(in);
        close(out);
        errno = error;
    }
    return result;
}
