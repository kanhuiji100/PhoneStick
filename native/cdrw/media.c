#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "media_linux.h"
#include "media_meta.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MEDIA_SECTOR_SIZE 2048u
#define DEFAULT_CAPACITY_LBA 358400u
#define DECODE_BATCH 16u
#define IO_CHUNK_MAX ((size_t)1 << 30)
#define META_PREFIX_SIZE offsetof(cdrw_meta_t, crc)
#define META_XA_BITMAP_SIZE(count) (((count) + 7u) / 8u)
#define META_MAX_SIZE (CDRW_META_SIZE + MEDIA_MAX_SESSIONS * sizeof(uint32_t) + \
                       META_XA_BITMAP_SIZE(MEDIA_MAX_SESSIONS))

/* V5 stores full-width starts followed by a packed XA bitmap (LSB first).
 * The existing prefix, track count and trailing CRC32 retain their meaning. */
#define MEDIA_META_VERSION_XA_WIDE 5u
/* Under REINITIALIZE, reserved[1..3] contain operation, nominal and target. */
#define META_PENDING_ERASE UINT32_C(0x4c4e5801)
#define META_PENDING_FORMAT UINT32_C(0x4c4e5802)

_Static_assert(sizeof(off_t) >= 8, "64-bit image offsets are required");
_Static_assert(sizeof(cdrw_meta_t) == CDRW_META_SIZE, "legacy sidecar size");
_Static_assert(META_MAX_SIZE <= 512, "sidecar fits in one sector");

typedef struct {
    int fd;
    int dir_fd;
    char name[MEDIA_PATH_MAX];
    char meta_name[MEDIA_PATH_MAX + sizeof(".meta")];
    media_status_t status;
    bool meta_dirty;
    media_operation_t operation;
    uint32_t operation_capacity;
    bool operation_cleared;
} media_image_t;

static media_image_t s_media = { .fd = -1, .dir_fd = -1 };
static char s_reload_path[MEDIA_PATH_MAX];
static char s_image_directory[MEDIA_PATH_MAX];
static atomic_uint s_temp_number;
static uint8_t s_decode[DECODE_BATCH * MEDIA_SECTOR_SIZE];

static bool fail_with(int error)
{
    errno = error;
    return false;
}

static uint64_t image_bytes(uint32_t sectors)
{
    return (uint64_t)sectors * MEDIA_SECTOR_SIZE;
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8u * i));
}

static void close_image(media_image_t *image)
{
    int error = errno;
    if (image->fd >= 0) close(image->fd);
    if (image->dir_fd >= 0) close(image->dir_fd);
    image->fd = image->dir_fd = -1;
    image->operation = MEDIA_IDLE;
    errno = error;
}

static void split_path(const char *path, char dir[MEDIA_PATH_MAX], const char **name)
{
    const char *slash = strrchr(path, '/');
    *name = slash ? slash + 1 : path;
    if (!slash || slash == path) {
        strcpy(dir, slash ? "/" : ".");
        return;
    }
    size_t length = (size_t)(slash - path);
    memcpy(dir, path, length);
    dir[length] = '\0';
}

static bool open_directory(media_image_t *image, const char *path)
{
    if (!path || !*path) return fail_with(EINVAL);
    if (strlen(path) >= MEDIA_PATH_MAX) return fail_with(ENAMETOOLONG);
    char dir[MEDIA_PATH_MAX];
    const char *name;
    split_path(path, dir, &name);
    if (!*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return fail_with(EINVAL);
    strcpy(image->name, name);
    snprintf(image->meta_name, sizeof(image->meta_name), "%s.meta", name);
    image->dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return image->dir_fd >= 0;
}

static bool same_inode(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool stat_named_image(const media_image_t *image, int fd, struct stat *file)
{
    struct stat named;
    if (fstat(fd, file) < 0 || fstatat(image->dir_fd, image->name, &named, AT_SYMLINK_NOFOLLOW) < 0)
        return false;
    if (!S_ISREG(file->st_mode)) return fail_with(EINVAL);
    if (!same_inode(file, &named)) return fail_with(ESTALE);
    return true;
}

static bool lock_fd(int fd)
{
    int result;
    do result = flock(fd, LOCK_EX | LOCK_NB); while (result < 0 && errno == EINTR);
    return result == 0;
}

static bool open_and_lock(media_image_t *image, bool writable, int reuse_fd, struct stat *info)
{
    if (reuse_fd >= 0 && stat_named_image(image, reuse_fd, info)) {
        image->fd = fcntl(reuse_fd, F_DUPFD_CLOEXEC, 0);
        return image->fd >= 0;
    }
    int flags = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | (writable ? O_RDWR : O_RDONLY);
    image->fd = openat(image->dir_fd, image->name, flags);
    return image->fd >= 0 && lock_fd(image->fd) && stat_named_image(image, image->fd, info);
}

int media_lock_image(const char *path, bool writable)
{
    media_image_t image = { .fd = -1, .dir_fd = -1 };
    struct stat info;
    int fd = -1;
    if (open_directory(&image, path) && open_and_lock(&image, writable, -1, &info)) {
        fd = image.fd;
        image.fd = -1;
    }
    close_image(&image);
    return fd;
}

static bool read_at(int fd, void *dst, size_t size, off_t offset, size_t *received)
{
    uint8_t *out = dst;
    *received = 0;
    while (*received < size) {
        size_t left = size - *received;
        ssize_t n = pread(fd, out + *received, left < IO_CHUNK_MAX ? left : IO_CHUNK_MAX,
                          offset + (off_t)*received);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        *received += (size_t)n;
    }
    return true;
}

static bool write_at(int fd, const void *src, size_t size, off_t offset)
{
    const uint8_t *in = src;
    size_t written = 0;
    while (written < size) {
        size_t left = size - written;
        ssize_t n = pwrite(fd, in + written, left < IO_CHUNK_MAX ? left : IO_CHUNK_MAX,
                           offset + (off_t)written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? false : fail_with(EIO);
        written += (size_t)n;
    }
    return true;
}

static bool sync_fd(int fd)
{
    int result;
    do result = fsync(fd); while (result < 0 && errno == EINTR);
    return result == 0;
}

static bool resize_fd(int fd, off_t size)
{
    int result;
    do result = ftruncate(fd, size); while (result < 0 && errno == EINTR);
    return result == 0;
}

static bool operation_active(const media_image_t *image)
{
    return image->operation == MEDIA_FORMATTING || image->operation == MEDIA_ERASING;
}

static void read_iso_label(media_status_t *status, const uint8_t *sector)
{
    char label[33];
    memcpy(label, sector + 40, sizeof(label) - 1);
    size_t size = sizeof(label) - 1;
    while (size && (label[size - 1] == ' ' || label[size - 1] == '\0')) --size;
    label[size] = '\0';
    if (label[0]) util_safe_copy(status->label, sizeof(status->label), label);
}

static void describe_image(media_image_t *image, const char *path, bool iso)
{
    media_status_t *status = &image->status;
    status->kind = iso ? MEDIA_KIND_ISO : MEDIA_KIND_CDRW;
    status->writable = !iso;
    strcpy(status->path, path);
    util_safe_copy(status->name, sizeof(status->name), image->name);
    char *dot = strrchr(status->name, '.');
    if (dot) *dot = '\0';
    util_safe_copy(status->label, sizeof(status->label), status->name);
}

static bool decode_meta(media_image_t *image, const uint8_t *buf, size_t size)
{
    media_status_t *status = &image->status;
    if (memcmp(buf, CDRW_META_MAGIC, 8) != 0 ||
        get_le32(buf + size - 4) != util_crc32(buf, size - 4)) return fail_with(EINVAL);

    uint16_t version = get_le16(buf + 8);
    uint16_t flags = get_le16(buf + 10);
    uint32_t capacity = get_le32(buf + 12);
    uint32_t data = get_le32(buf + 16);
    uint32_t nwa = get_le32(buf + 20);
    uint32_t track = get_le32(buf + 24);
    uint32_t count = get_le32(buf + 28);
    if (flags & CDRW_META_FLAG_REINITIALIZE) {
        uint32_t marker = get_le32(buf + 32);
        image->operation = MEDIA_FORMAT_ERROR;
        if (marker == META_PENDING_ERASE || marker == META_PENDING_FORMAT) {
            uint32_t nominal = get_le32(buf + 36);
            uint32_t target = get_le32(buf + 40);
            if (!nominal || !target || target > nominal ||
                (marker == META_PENDING_ERASE && target != nominal) ||
                (status->nominal_lba && status->nominal_lba != nominal)) return fail_with(EINVAL);
            status->nominal_lba = nominal;
            image->operation = marker == META_PENDING_FORMAT ? MEDIA_FORMATTING : MEDIA_ERASING;
            image->operation_capacity = target;
        }
    }
    if (!capacity || capacity > status->nominal_lba) return fail_with(EINVAL);

    bool wide = version == MEDIA_META_VERSION_XA_WIDE;
    bool xa_table = version == CDRW_META_VERSION_XA;
    bool has_table = wide || xa_table || version == CDRW_META_VERSION_SESSIONS;
    if (has_table) {
        if (count < ((wide || xa_table) ? 1u : 2u) || count > MEDIA_MAX_SESSIONS ||
            size != CDRW_META_SIZE + count * sizeof(uint32_t) + (wide ? META_XA_BITMAP_SIZE(count) : 0) ||
            (flags & (CDRW_META_FLAG_BLANK | CDRW_META_FLAG_FORMATTED)) ||
            ((flags & CDRW_META_FLAG_COMPLETE) && (flags & CDRW_META_FLAG_SESSION_OPEN)) ||
            data > capacity || nwa != data || track >= capacity || track > data ||
            (track == data && !(flags & CDRW_META_FLAG_SESSION_OPEN))) return fail_with(EINVAL);
        const uint8_t *entries = buf + META_PREFIX_SIZE;
        const uint8_t *bitmap = entries + count * sizeof(uint32_t);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t entry = get_le32(entries + i * sizeof(uint32_t));
            if (wide) {
                status->session_xa[i] = (bitmap[i / 8u] & (1u << (i % 8u))) != 0;
            } else if (xa_table) {
                status->session_xa[i] = (entry & CDRW_META_XA_BIT) != 0;
                entry &= ~CDRW_META_XA_BIT;
            }
            if (i && entry <= status->session_starts[i - 1]) return fail_with(EINVAL);
            status->session_starts[i] = entry;
        }
        if (status->session_starts[count - 1] != track) return fail_with(EINVAL);
        status->session_count = (uint8_t)count;
    } else if ((version != 1u && version != CDRW_META_VERSION) || size != CDRW_META_SIZE) {
        return fail_with(EINVAL);
    }

    status->capacity_lba = capacity;
    status->blank = (flags & CDRW_META_FLAG_BLANK) != 0;
    status->formatted = (flags & CDRW_META_FLAG_FORMATTED) != 0;
    status->complete = (flags & CDRW_META_FLAG_COMPLETE) != 0 && !status->blank;
    status->session_open = (flags & CDRW_META_FLAG_SESSION_OPEN) != 0 && !status->blank && !status->complete;
    status->write_protected = (flags & CDRW_META_FLAG_WRITE_PROTECTED) != 0;
    status->data_lba = data < capacity ? data : capacity;
    status->track_start = track;
    if (status->blank) {
        status->data_lba = 0;
        status->track_start = 0;
    }
    /* Older finalized discs could omit the recorded extent or set a stale NWA. */
    if (status->complete && !status->formatted && !status->data_lba) status->data_lba = capacity;
    if (status->formatted || (!has_table && status->track_start >= status->data_lba)) status->track_start = 0;
    status->nwa = status->data_lba;
    if (status->formatted && (status->blank || !status->complete || status->session_open)) {
        status->blank = false;
        status->complete = true;
        status->session_open = false;
        image->meta_dirty = true;
    }
    if (!status->formatted && !status->data_lba && !status->session_open) {
        status->blank = true;
        status->complete = false;
    }
    if (status->blank && capacity != status->nominal_lba) {
        status->capacity_lba = status->nominal_lba;
        image->meta_dirty = true;
    }
    return true;
}

static bool load_meta(media_image_t *image, bool *missing)
{
    *missing = false;
    int fd = openat(image->dir_fd, image->meta_name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        *missing = errno == ENOENT;
        return *missing;
    }
    struct stat info;
    uint8_t buf[META_MAX_SIZE];
    size_t received = 0;
    bool ok = fstat(fd, &info) == 0;
    if (ok && (!S_ISREG(info.st_mode) || info.st_size < (off_t)CDRW_META_SIZE ||
               info.st_size > (off_t)META_MAX_SIZE))
        ok = fail_with(EINVAL);
    if (ok) ok = read_at(fd, buf, (size_t)info.st_size, 0, &received);
    int error = errno;
    close(fd);
    if (!ok) return fail_with(error);
    if (received != (size_t)info.st_size) return fail_with(EIO);
    return decode_meta(image, buf, received);
}

static int create_temp(int dir_fd, char name[64])
{
    for (unsigned i = 0; i < 128; ++i) {
        unsigned number = atomic_fetch_add_explicit(&s_temp_number, 1u, memory_order_relaxed);
        snprintf(name, 64, ".cdrw-tmp-%ld-%u", (long)getpid(), number);
        int fd = openat(dir_fd, name, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0666);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

static bool publish_new(int dir_fd, const char *temp, const char *name)
{
#ifdef SYS_renameat2
    /* Linux RENAME_NOREPLACE is atomic on ext4 and F2FS. */
    if (syscall(SYS_renameat2, dir_fd, temp, dir_fd, name, 1u) == 0) return true;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return false;
#endif
    if (linkat(dir_fd, temp, dir_fd, name, 0) < 0) return false;
    unlinkat(dir_fd, temp, 0);
    return true;
}

static size_t encode_meta(const media_image_t *image, uint8_t buf[META_MAX_SIZE])
{
    const media_status_t *status = &image->status;
    memset(buf, 0, META_MAX_SIZE);
    memcpy(buf, CDRW_META_MAGIC, 8);
    uint16_t flags = 0;
    if (status->blank) flags |= CDRW_META_FLAG_BLANK;
    if (status->formatted) flags |= CDRW_META_FLAG_FORMATTED;
    if (status->complete) flags |= CDRW_META_FLAG_COMPLETE;
    if (status->session_open) flags |= CDRW_META_FLAG_SESSION_OPEN;
    if (status->write_protected) flags |= CDRW_META_FLAG_WRITE_PROTECTED;
    if (image->operation != MEDIA_IDLE) flags |= CDRW_META_FLAG_REINITIALIZE;
    put_le16(buf + 10, flags);
    put_le32(buf + 12, status->capacity_lba);
    put_le32(buf + 16, status->data_lba);
    put_le32(buf + 20, status->nwa);
    put_le32(buf + 24, status->track_start);
    if (operation_active(image)) {
        put_le32(buf + 32, image->operation == MEDIA_ERASING ? META_PENDING_ERASE : META_PENDING_FORMAT);
        put_le32(buf + 36, status->nominal_lba);
        put_le32(buf + 40, image->operation_capacity);
    }

    uint16_t version = CDRW_META_VERSION;
    size_t end = META_PREFIX_SIZE;
    uint32_t count = status->session_count;
    bool any_xa = false;
    bool any_high_start = false;
    for (uint32_t i = 0; i < count; ++i) {
        any_xa |= status->session_xa[i];
        any_high_start |= (status->session_starts[i] & CDRW_META_XA_BIT) != 0;
    }
    if (count > 1 || any_xa) {
        bool wide = any_xa && any_high_start;
        version = wide ? MEDIA_META_VERSION_XA_WIDE :
            (any_xa ? CDRW_META_VERSION_XA : CDRW_META_VERSION_SESSIONS);
        put_le32(buf + 28, count);
        uint8_t *bitmap = buf + end + count * sizeof(uint32_t);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t entry = status->session_starts[i];
            if (status->session_xa[i]) {
                if (wide) bitmap[i / 8u] |= (uint8_t)(1u << (i % 8u));
                else entry |= CDRW_META_XA_BIT;
            }
            put_le32(buf + end, entry);
            end += sizeof(uint32_t);
        }
        if (wide) end += META_XA_BITMAP_SIZE(count);
    }
    put_le16(buf + 8, version);
    put_le32(buf + end, util_crc32(buf, end));
    return end + 4;
}

static bool save_meta(media_image_t *image, bool new_sidecar)
{
    struct stat info;
    if (!stat_named_image(image, image->fd, &info)) return false;
    uint8_t buf[META_MAX_SIZE];
    size_t size = encode_meta(image, buf);
    char temp[64];
    int fd = create_temp(image->dir_fd, temp);
    if (fd < 0) return false;
    bool ok = write_at(fd, buf, size, 0) && sync_fd(fd);
    int error = errno;
    if (close(fd) < 0 && ok) {
        ok = false;
        error = errno;
    }
    if (ok) {
        ok = new_sidecar ? publish_new(image->dir_fd, temp, image->meta_name) :
            renameat(image->dir_fd, temp, image->dir_fd, image->meta_name) == 0;
        error = errno;
    }
    if (!ok) {
        unlinkat(image->dir_fd, temp, 0);
        return fail_with(error);
    }
    if (!sync_fd(image->dir_fd)) return false;
    image->meta_dirty = false;
    return true;
}

static bool infer_cdrw_state(media_image_t *image)
{
    media_status_t *status = &image->status;
    uint8_t sector[MEDIA_SECTOR_SIZE];
    size_t received;
    status->blank = true;
    if (!read_at(image->fd, sector, sizeof(sector), (off_t)image_bytes(16), &received)) return false;
    if (received >= 88 && memcmp(sector + 1, "CD001", 5) == 0) {
        uint32_t volume = get_le32(sector + 80);
        status->data_lba = volume && volume < status->capacity_lba ? volume : status->capacity_lba;
        if (received >= 96) read_iso_label(status, sector);
    } else if (received >= 6 && memcmp(sector + 1, "BEA01", 5) == 0) {
        status->data_lba = status->capacity_lba;
        util_safe_copy(status->label, sizeof(status->label), "UDF DATA");
    } else {
        if (!read_at(image->fd, sector, sizeof(sector), 0, &received)) return false;
        for (size_t i = 0; i < received; ++i) {
            if (!sector[i]) continue;
            status->data_lba = status->capacity_lba;
            util_safe_copy(status->label, sizeof(status->label), "RAW DATA");
            break;
        }
    }
    if (status->data_lba) {
        status->blank = false;
        status->complete = true;
        status->nwa = status->data_lba;
    }
    image->meta_dirty = true;
    return true;
}

static bool set_nominal_size(media_image_t *image, const struct stat *info)
{
    uint64_t sectors = (uint64_t)info->st_size / MEDIA_SECTOR_SIZE;
    if (sectors > UINT32_MAX) return fail_with(EFBIG);
    image->status.capacity_lba = image->status.nominal_lba = (uint32_t)sectors;
    return true;
}

static bool sync_image(media_image_t *image)
{
    if (!image->status.present) return fail_with(ENODEV);
    if (image->operation != MEDIA_IDLE) return fail_with(EBUSY);
    if (image->status.kind == MEDIA_KIND_ISO) return true;
    return sync_fd(image->fd) && (!image->meta_dirty || save_meta(image, false));
}

static bool start_operation(media_image_t *image, media_operation_t op, uint32_t blocks)
{
    media_status_t *status = &image->status;
    if (op != MEDIA_FORMATTING && op != MEDIA_ERASING) return fail_with(EINVAL);
    if (operation_active(image)) return fail_with(EBUSY);
    if (!status->present) return fail_with(ENODEV);
    if (!status->writable || status->write_protected) return fail_with(EROFS);
    uint32_t target = op == MEDIA_ERASING ? status->nominal_lba : blocks;
    if (!target) target = status->capacity_lba;
    if (!target || target > status->nominal_lba) return fail_with(EINVAL);
    image->operation_capacity = target;
    image->operation_cleared = false;
    image->operation = op;
    /* The marker and its directory entry must survive a crash before truncate. */
    if (!save_meta(image, false)) {
        image->operation = MEDIA_FORMAT_ERROR;
        return false;
    }
    return true;
}

static void step_operation(media_image_t *image)
{
    if (!operation_active(image)) return;
    media_status_t *status = &image->status;
    if (!image->operation_cleared) {
        /* Truncate walks allocated extents, including on F2FS. Re-extending the
         * same inode creates holes without touching the unallocated range. */
        struct stat info;
        if (!stat_named_image(image, image->fd, &info) || !resize_fd(image->fd, 0) ||
            !resize_fd(image->fd, (off_t)image_bytes(status->nominal_lba)) || !sync_fd(image->fd)) {
            image->operation = MEDIA_FORMAT_ERROR;
            return;
        }
        image->operation_cleared = true;
        return;
    }
    bool formatted = image->operation == MEDIA_FORMATTING;
    status->capacity_lba = image->operation_capacity;
    status->blank = !formatted;
    status->formatted = formatted;
    status->complete = formatted;
    status->session_open = false;
    status->data_lba = status->nwa = status->track_start = 0;
    status->session_count = formatted ? 1 : 0;
    memset(status->session_starts, 0, sizeof(status->session_starts));
    memset(status->session_xa, 0, sizeof(status->session_xa));
    image->meta_dirty = true;
    image->operation = MEDIA_IDLE;
    if (!save_meta(image, false)) image->operation = MEDIA_FORMAT_ERROR;
}

static bool finish_operation(media_image_t *image)
{
    while (operation_active(image)) step_operation(image);
    return image->operation == MEDIA_IDLE;
}

static bool load_image(media_image_t *image, const char *path, int reuse_fd, bool recover)
{
    if (!path) return fail_with(EINVAL);
    bool iso = util_has_suffix_ci(path, ".iso");
    if (!iso && !util_has_suffix_ci(path, ".cdr")) return fail_with(EINVAL);
    struct stat info;
    if (!open_directory(image, path) || !open_and_lock(image, !iso, reuse_fd, &info) ||
        !set_nominal_size(image, &info)) return false;
    describe_image(image, path, iso);
    media_status_t *status = &image->status;
    if (iso) {
        status->complete = true;
        status->write_protected = true;
        status->data_lba = status->nwa = status->capacity_lba;
        status->session_count = 1;
        uint8_t sector[MEDIA_SECTOR_SIZE];
        size_t received;
        if (read_at(image->fd, sector, sizeof(sector), (off_t)image_bytes(16), &received) &&
            received >= 96 && memcmp(sector + 1, "CD001", 5) == 0) read_iso_label(status, sector);
    } else {
        bool missing;
        if (!load_meta(image, &missing)) return false;
        if (!status->nominal_lba) return fail_with(EINVAL);
        if (missing && !infer_cdrw_state(image)) return false;
        if (!status->blank && !status->session_count) {
            status->session_count = 1;
            status->session_starts[0] = status->track_start;
        }
        if (operation_active(image)) {
            if (recover) {
                /* On error keep the medium mounted and gated for BLANK retry/eject. */
                finish_operation(image);
            } else {
                image->operation = MEDIA_FORMAT_ERROR;
            }
        } else if (image->operation == MEDIA_IDLE && image->meta_dirty && !save_meta(image, missing)) {
            return false;
        }
    }
    status->present = true;
    return true;
}

static bool create_image(media_image_t *image, const char *path, uint32_t sectors)
{
    if (!path || !sectors || !util_has_suffix_ci(path, ".cdr")) return fail_with(EINVAL);
    if (!open_directory(image, path)) return false;
    struct stat info;
    if (fstatat(image->dir_fd, image->name, &info, AT_SYMLINK_NOFOLLOW) == 0) return fail_with(EEXIST);
    if (errno != ENOENT) return false;
    if (fstatat(image->dir_fd, image->meta_name, &info, AT_SYMLINK_NOFOLLOW) == 0) return fail_with(EEXIST);
    if (errno != ENOENT) return false;
    char temp[64];
    image->fd = create_temp(image->dir_fd, temp);
    if (image->fd < 0) return false;
    /* Prepare and lock the complete sparse inode before exposing its name. */
    bool ok = lock_fd(image->fd) && resize_fd(image->fd, (off_t)image_bytes(sectors)) &&
        sync_fd(image->fd) && publish_new(image->dir_fd, temp, image->name);
    if (!ok) {
        int error = errno;
        unlinkat(image->dir_fd, temp, 0);
        return fail_with(error);
    }
    describe_image(image, path, false);
    image->status.capacity_lba = image->status.nominal_lba = sectors;
    image->status.blank = image->status.present = true;
    if (save_meta(image, true)) return true;
    int error = errno;
    /* Roll back a failed publication. If a sidecar was already installed and
     * only its directory sync failed, keep the complete blank image pair. */
    if ((error == EEXIST ||
         (fstatat(image->dir_fd, image->meta_name, &info, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT)) &&
        stat_named_image(image, image->fd, &info)) {
        if (unlinkat(image->dir_fd, image->name, 0) == 0) sync_fd(image->dir_fd);
    }
    return fail_with(error);
}

static void install_image(media_image_t *image)
{
    image->status.generation = s_media.status.generation + 1;
    close_image(&s_media);
    s_media = *image;
    strcpy(s_reload_path, s_media.status.path);
}

bool media_init(void)
{
    close_image(&s_media);
    memset(&s_media, 0, sizeof(s_media));
    s_media.fd = s_media.dir_fd = -1;
    s_reload_path[0] = '\0';
    s_image_directory[0] = '\0';
    return true;
}

void media_shutdown(void)
{
    if (s_media.status.present && s_media.operation == MEDIA_IDLE) sync_image(&s_media);
    close_image(&s_media);
    s_media.status.present = false;
}

const media_status_t *media_get(void)
{
    return &s_media.status;
}

bool media_is_present(void)
{
    return s_media.status.present;
}

bool media_load(const char *path)
{
    if (!path) return fail_with(EINVAL);
    if (s_media.status.present && s_media.operation != MEDIA_FORMAT_ERROR && !sync_image(&s_media)) return false;
    media_image_t candidate = { .fd = -1, .dir_fd = -1 };
    int reuse_fd = strcmp(path, s_media.status.path) == 0 ? s_media.fd : -1;
    if (!load_image(&candidate, path, reuse_fd, true)) {
        close_image(&candidate);
        return false;
    }
    install_image(&candidate);
    return true;
}

bool media_reload(void)
{
    if (!s_reload_path[0]) return fail_with(ENOENT);
    return media_load(s_reload_path);
}

bool media_eject(void)
{
    if (!s_media.status.present) return fail_with(ENODEV);
    if (s_media.operation != MEDIA_FORMAT_ERROR && !sync_image(&s_media)) return false;
    close_image(&s_media);
    s_media.status.present = false;
    s_media.status.ejected_by_host = true;
    s_media.status.generation++;
    s_media.status.kind = MEDIA_KIND_NONE;
    return true;
}

bool media_save_meta(void)
{
    if (!s_media.status.present || s_media.status.kind != MEDIA_KIND_CDRW) return fail_with(ENODEV);
    if (s_media.operation != MEDIA_IDLE) return fail_with(EBUSY);
    return sync_fd(s_media.fd) && save_meta(&s_media, false);
}

bool media_sync(void)
{
    return sync_image(&s_media);
}

uint32_t media_default_capacity_lba(void)
{
    return DEFAULT_CAPACITY_LBA;
}

bool media_create_blank(const char *path, uint32_t sectors)
{
    if (s_media.status.present && s_media.operation != MEDIA_FORMAT_ERROR && !sync_image(&s_media)) return false;
    media_image_t candidate = { .fd = -1, .dir_fd = -1 };
    if (!create_image(&candidate, path, sectors)) {
        close_image(&candidate);
        return false;
    }
    install_image(&candidate);
    return true;
}

bool media_create_blank_offline(const char *path, uint32_t sectors)
{
    media_image_t image = { .fd = -1, .dir_fd = -1 };
    bool ok = create_image(&image, path, sectors);
    close_image(&image);
    return ok;
}

bool media_blank_offline(const char *path)
{
    if (!path || !util_has_suffix_ci(path, ".cdr")) return fail_with(EINVAL);
    media_image_t image = { .fd = -1, .dir_fd = -1 };
    bool ok = load_image(&image, path, -1, false) &&
        start_operation(&image, MEDIA_ERASING, 0) && finish_operation(&image);
    close_image(&image);
    return ok;
}

bool media_reclaim_size(const char *path, int fd, uint64_t *bytes)
{
    if (!path || !util_has_suffix_ci(path, ".cdr") || fd < 0 || !bytes) return fail_with(EINVAL);
    media_image_t image = { .fd = -1, .dir_fd = -1 };
    struct stat info;
    bool missing;
    bool ok = open_directory(&image, path) && stat_named_image(&image, fd, &info) &&
        set_nominal_size(&image, &info) && load_meta(&image, &missing);
    if (ok) {
        if (image.operation != MEDIA_IDLE) ok = fail_with(EBUSY);
        else if (missing || !image.status.formatted) ok = fail_with(EINVAL);
        else *bytes = image_bytes(image.status.capacity_lba);
    }
    close_image(&image);
    return ok;
}

bool media_set_image_directory(const char *path)
{
    if (!path || !*path) return fail_with(EINVAL);
    if (strlen(path) >= sizeof(s_image_directory)) return fail_with(ENAMETOOLONG);
    struct stat info;
    if (stat(path, &info) < 0) return false;
    if (!S_ISDIR(info.st_mode)) return fail_with(ENOTDIR);
    strcpy(s_image_directory, path);
    return true;
}

bool media_new_blank(char *out_path, size_t out_path_size)
{
    char dir[MEDIA_PATH_MAX];
    const char *name;
    if (s_image_directory[0]) strcpy(dir, s_image_directory);
    else split_path(s_reload_path, dir, &name);
    const char *separator = dir[strlen(dir) - 1] == '/' ? "" : "/";
    for (unsigned i = 1; i <= 99; ++i) {
        char path[MEDIA_PATH_MAX];
        int length = snprintf(path, sizeof(path), "%s%sDISC%02u.CDR", dir, separator, i);
        if (length < 0 || (size_t)length >= sizeof(path)) return fail_with(ENAMETOOLONG);
        if (out_path && out_path_size && (size_t)length >= out_path_size) return fail_with(ENOSPC);
        if (media_create_blank(path, DEFAULT_CAPACITY_LBA)) {
            if (out_path && out_path_size) strcpy(out_path, path);
            return true;
        }
        if (errno != EEXIST) return false;
    }
    return fail_with(EEXIST);
}

bool media_can_write(uint32_t lba, uint32_t blocks)
{
    const media_status_t *status = &s_media.status;
    if (s_media.operation != MEDIA_IDLE || !status->present || !status->writable || status->write_protected)
        return false;
    if (!blocks || (uint64_t)lba + blocks > status->capacity_lba) return false;
    if (status->formatted) return true;
    if (status->complete) return false;
    if (status->session_open) {
        /* A retry can rewrite a current track and may never touch a closed track. */
        return lba >= status->track_start && (status->session_count == 1 || lba <= status->nwa);
    }
    return status->session_count < MEDIA_MAX_SESSIONS && (status->blank || lba == status->nwa);
}

bool media_read_blocks(uint32_t lba, void *dst, uint32_t blocks)
{
    media_status_t *status = &s_media.status;
    uint64_t bytes = image_bytes(blocks);
    if (s_media.operation != MEDIA_IDLE || !status->present || !dst || !blocks ||
        (uint64_t)lba + blocks > status->capacity_lba || bytes > SIZE_MAX) return false;
    uint32_t recorded = blocks;
    if (status->kind == MEDIA_KIND_CDRW) {
        if (status->blank || lba >= status->data_lba) recorded = 0;
        else if (recorded > status->data_lba - lba) recorded = status->data_lba - lba;
    }
    size_t received = 0;
    if (recorded && !read_at(s_media.fd, dst, (size_t)image_bytes(recorded), (off_t)image_bytes(lba), &received))
        return false;
    if (received < bytes) memset((uint8_t *)dst + received, 0, (size_t)(bytes - received));
    status->read_count++;
    return true;
}

static void open_session(media_status_t *status, bool xa)
{
    status->track_start = status->nwa;
    status->session_xa[status->session_count] = xa;
    status->session_starts[status->session_count++] = status->track_start;
    status->blank = false;
    status->session_open = true;
}

static bool write_payload(uint32_t lba, const void *src, uint32_t blocks, bool xa)
{
    media_status_t *status = &s_media.status;
    if (!write_at(s_media.fd, src, (size_t)image_bytes(blocks), (off_t)image_bytes(lba))) return false;
    if (!status->formatted) {
        if (!status->session_open) open_session(status, xa);
        else if (status->track_start == status->data_lba) {
            /* The first payload establishes the definitive type of a reservation. */
            status->session_xa[status->session_count - 1] = xa;
        }
    }
    uint32_t end = lba + blocks;
    if (end > status->data_lba) status->data_lba = end;
    status->nwa = status->data_lba;
    status->write_count++;
    s_media.meta_dirty = true;
    return true;
}

/* Complete data frames, shortened Mode 2 frames, and XA subheader + payload. */
static int payload_offset(const uint8_t *src, uint32_t source_size)
{
    static const uint8_t sync[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
    unsigned header = 0;
    switch (source_size) {
    case 2352:
    case 2368:
    case 2448:
        if (memcmp(src, sync, sizeof(sync)) != 0) return -1;
        if (src[15] == 1) return 16;
        if (src[15] != 2) return -1;
        header = 16;
        break;
    case 2056:
    case 2332:
    case 2336:
        break;
    default:
        return -1;
    }
    const uint8_t *sub = src + header;
    if (memcmp(sub, sub + 4, 4) || (sub[2] & 0x20)) return -1;
    return (int)header + 8;
}

media_write_result_t media_write_sectors(uint32_t lba, const void *src, uint32_t blocks,
                                        uint32_t source_size, media_sector_mode_t mode)
{
    if (!src || !media_can_write(lba, blocks) || (uint64_t)blocks * source_size > SIZE_MAX)
        return MEDIA_WRITE_ERROR;
    const media_status_t *status = &s_media.status;
    bool recorded = status->session_open && status->data_lba > status->track_start;
    bool previous_xa = status->session_open && status->session_xa[status->session_count - 1];
    bool xa = mode == MEDIA_XA_FORM1 || (mode == MEDIA_MODE_AUTO && previous_xa);
    const uint8_t *in = src;
    int offset = 0;
    if (source_size != MEDIA_SECTOR_SIZE) {
        offset = payload_offset(in, source_size);
        if (offset < 0) return MEDIA_WRITE_BAD_FORMAT;
        xa = offset != 16;
        if (mode != MEDIA_MODE_AUTO && xa != (mode == MEDIA_XA_FORM1)) return MEDIA_WRITE_BAD_FORMAT;
        for (uint32_t i = 1; i < blocks; ++i) {
            if (payload_offset(in + (size_t)i * source_size, source_size) != offset)
                return MEDIA_WRITE_BAD_FORMAT;
        }
    }
    if ((status->formatted && xa) || (recorded && previous_xa != xa)) return MEDIA_WRITE_BAD_FORMAT;
    if (!offset) return write_payload(lba, src, blocks, xa) ? MEDIA_WRITE_OK : MEDIA_WRITE_ERROR;
    while (blocks) {
        uint32_t batch = blocks < DECODE_BATCH ? blocks : DECODE_BATCH;
        for (uint32_t i = 0; i < batch; ++i, in += source_size) {
            memcpy(s_decode + i * MEDIA_SECTOR_SIZE, in + offset, MEDIA_SECTOR_SIZE);
        }
        if (!write_payload(lba, s_decode, batch, xa)) return MEDIA_WRITE_ERROR;
        lba += batch;
        blocks -= batch;
    }
    return MEDIA_WRITE_OK;
}

media_operation_t media_operation(void)
{
    return s_media.operation;
}

uint16_t media_operation_progress(void)
{
    return operation_active(&s_media) && s_media.operation_cleared ? UINT16_MAX / 2u : 0;
}

bool media_start_operation(media_operation_t op, uint32_t blocks)
{
    return start_operation(&s_media, op, blocks);
}

void media_step_operation(void)
{
    step_operation(&s_media);
}

bool media_blank(void)
{
    return start_operation(&s_media, MEDIA_ERASING, 0) && finish_operation(&s_media);
}

bool media_format_capacity(uint32_t blocks)
{
    return start_operation(&s_media, MEDIA_FORMATTING, blocks) && finish_operation(&s_media);
}

bool media_format(void)
{
    return media_format_capacity(0);
}

bool media_is_formatted(void)
{
    return s_media.status.present && s_media.status.formatted;
}

bool media_close_session(bool finalize)
{
    media_status_t *status = &s_media.status;
    if (s_media.operation != MEDIA_IDLE || !status->present || !status->writable || status->write_protected)
        return false;
    if (status->session_open) {
        if (status->track_start == status->data_lba) {
            /* A reservation closed before its first WRITE creates no track. */
            status->session_count--;
            status->session_starts[status->session_count] = 0;
            status->session_xa[status->session_count] = false;
            status->track_start = status->session_count ? status->session_starts[status->session_count - 1] : 0;
            status->blank = status->session_count == 0;
        }
        status->session_open = false;
        s_media.meta_dirty = true;
    }
    if (finalize && !status->blank && !status->complete) {
        status->complete = true;
        s_media.meta_dirty = true;
    }
    return media_sync();
}

bool media_reserve_track(uint32_t lba, uint32_t blocks, bool xa)
{
    media_status_t *status = &s_media.status;
    if (s_media.operation != MEDIA_IDLE || !status->present || !status->writable || status->write_protected ||
        (uint64_t)lba + blocks > status->capacity_lba) return false;
    if (status->formatted) return true;
    if (status->complete) return false;
    if (status->session_open) return lba == status->nwa || lba == status->track_start;
    if (lba != status->nwa || lba >= status->capacity_lba || status->session_count == MEDIA_MAX_SESSIONS)
        return false;
    open_session(status, xa);
    s_media.meta_dirty = true;
    return true;
}
