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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define SECTOR_SIZE 2048u
#define CHECK(expr) do {                                                         \
    if (!(expr)) {                                                               \
        fprintf(stderr, "%s:%d: %s (errno=%d: %s)\n",                            \
                __FILE__, __LINE__, #expr, errno, strerror(errno));               \
        exit(1);                                                                 \
    }                                                                            \
} while (0)

static off_t sector_offset(uint32_t lba)
{
    return (off_t)((uint64_t)lba * SECTOR_SIZE);
}

static struct stat file_info(const char *path)
{
    struct stat info;
    CHECK(stat(path, &info) == 0);
    return info;
}

static unsigned read_version(const char *path)
{
    char sidecar[MEDIA_PATH_MAX + sizeof(".meta")];
    snprintf(sidecar, sizeof(sidecar), "%s.meta", path);
    int fd = open(sidecar, O_RDONLY);
    CHECK(fd >= 0);
    uint8_t buf[512];
    ssize_t size = read(fd, buf, sizeof(buf));
    CHECK(size >= 48 && close(fd) == 0);
    CHECK(memcmp(buf, "RPCDRW01", 8) == 0 && buf[9] == 0);
    uint32_t crc = util_crc32(buf, (size_t)size - 4);
    for (unsigned i = 0; i < 4; ++i) CHECK(buf[size - 4 + i] == (uint8_t)(crc >> (8u * i)));
    return buf[8];
}

static void check_sector(uint32_t lba, uint8_t value)
{
    uint8_t data[SECTOR_SIZE];
    CHECK(media_read_blocks(lba, data, 1));
    for (size_t i = 0; i < sizeof(data); ++i) CHECK(data[i] == value);
}

static void test_full_capacity(const char *path)
{
    uint8_t sectors[2 * SECTOR_SIZE];
    memset(sectors, 0xae, sizeof(sectors));
    CHECK(media_create_blank_offline(path, UINT32_MAX));
    CHECK(!media_is_present() && read_version(path) == 2);
    struct stat sparse = file_info(path);
    CHECK(sparse.st_size == sector_offset(UINT32_MAX) && sparse.st_blocks == 0);
    CHECK(!media_create_blank_offline(path, 100) && errno == EEXIST);
    CHECK(media_load(path));
    CHECK(media_get()->capacity_lba == UINT32_MAX && media_get()->blank);
    CHECK(media_lock_image(path, true) == -1 && errno == EWOULDBLOCK);
    CHECK(!media_blank_offline(path) && errno == EWOULDBLOCK);
    check_sector(UINT32_MAX - 1, 0);
    CHECK(!media_read_blocks(UINT32_MAX, sectors, 1));
    CHECK(!media_can_write(UINT32_MAX - 1, 2));

    uint32_t first_lba = UINT32_MAX - 4;
    CHECK(media_write_sectors(first_lba, sectors, 1, SECTOR_SIZE, MEDIA_XA_FORM1) == MEDIA_WRITE_OK);
    CHECK(media_close_session(false) && read_version(path) == 4);
    CHECK(media_write_sectors(first_lba + 1, sectors, 1, SECTOR_SIZE, MEDIA_MODE1) == MEDIA_WRITE_OK);
    CHECK(media_close_session(false) && read_version(path) == 5);
    CHECK(media_write_sectors(first_lba + 2, sectors, 2, SECTOR_SIZE, MEDIA_XA_FORM1) == MEDIA_WRITE_OK);
    CHECK(media_close_session(true) && read_version(path) == 5);
    CHECK(media_reload());
    const media_status_t *status = media_get();
    CHECK(status->complete && status->session_count == 3 && status->data_lba == UINT32_MAX);
    CHECK(status->session_starts[0] == 0 && status->session_xa[0]);
    CHECK(status->session_starts[1] == first_lba + 1 && !status->session_xa[1]);
    CHECK(status->session_starts[2] == first_lba + 2 && status->session_xa[2]);
    check_sector(16, 0);
    check_sector(UINT32_MAX - 1, 0xae);

    struct stat recorded = file_info(path);
    CHECK(recorded.st_blocks > 0);
    CHECK(media_format_capacity(1024));
    CHECK(media_get()->capacity_lba == 1024 && media_get()->nominal_lba == UINT32_MAX);
    sparse = file_info(path);
    CHECK(sparse.st_size == recorded.st_size && sparse.st_ino == recorded.st_ino && sparse.st_blocks == 0);
    check_sector(1000, 0);
    CHECK(media_eject());
    int fd = media_lock_image(path, true);
    CHECK(fd >= 0);
    uint64_t bytes;
    CHECK(media_reclaim_size(path, fd, &bytes) && bytes == 1024 * SECTOR_SIZE);
    CHECK(!media_load(path) && errno == EWOULDBLOCK);
    CHECK(close(fd) == 0);
    CHECK(media_blank_offline(path) && !media_is_present());
    CHECK(media_reload() && media_get()->blank && media_get()->capacity_lba == UINT32_MAX);
    CHECK(media_eject());
}

static void test_crash_recovery(const char *path)
{
    CHECK(media_create_blank_offline(path, 32768));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        CHECK(media_load(path));
        uint8_t sector[SECTOR_SIZE] = {0xab};
        CHECK(media_write_sectors(32000, sector, 1, SECTOR_SIZE, MEDIA_MODE1) == MEDIA_WRITE_OK);
        CHECK(media_sync());
        CHECK(media_start_operation(MEDIA_FORMATTING, 320));
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    int fd = media_lock_image(path, true);
    CHECK(fd >= 0);
    uint64_t bytes;
    CHECK(!media_reclaim_size(path, fd, &bytes));
    /* Persist the intermediate zero length to simulate loss before re-extension. */
    CHECK(ftruncate(fd, 0) == 0 && fsync(fd) == 0 && close(fd) == 0);
    CHECK(media_load(path));
    CHECK(media_operation() == MEDIA_IDLE && media_is_formatted());
    CHECK(media_get()->capacity_lba == 320 && media_get()->nominal_lba == 32768);
    struct stat recovered = file_info(path);
    CHECK(recovered.st_size == sector_offset(32768) && recovered.st_blocks == 0);
    CHECK(media_start_operation(MEDIA_ERASING, 0));
    CHECK(media_operation() == MEDIA_ERASING && media_operation_progress() == 0);
    media_step_operation();
    CHECK(media_operation() == MEDIA_ERASING && media_operation_progress() > 0);
    media_shutdown(); /* Crash window after clearing and syncing data, before the final sidecar. */
    CHECK(media_load(path));
    CHECK(media_operation() == MEDIA_IDLE && media_get()->blank && media_get()->capacity_lba == 32768);
    CHECK(media_eject());
}

static void create_iso_payload(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0400);
    CHECK(fd >= 0);
    uint8_t pvd[SECTOR_SIZE] = {1, 'C', 'D', '0', '0', '1'};
    memset(pvd + 40, ' ', 32);
    memcpy(pvd + 40, "LEGACY VOLUME", 13);
    pvd[80] = 24;
    CHECK(ftruncate(fd, sector_offset(64)) == 0);
    CHECK(pwrite(fd, pvd, sizeof(pvd), sector_offset(16)) == sizeof(pvd));
    CHECK(close(fd) == 0);
}

static void test_iso_and_import(const char *iso, const char *raw)
{
    create_iso_payload(iso);
    CHECK(media_load(iso));
    const media_status_t *status = media_get();
    CHECK(status->capacity_lba == 64 && status->data_lba == 64 && status->session_count == 1);
    CHECK(status->kind == MEDIA_KIND_ISO && status->write_protected && !status->writable);
    CHECK(strcmp(status->label, "LEGACY VOLUME") == 0);
    CHECK(!media_can_write(0, 1) && !media_blank());
    CHECK(media_lock_image(iso, false) == -1 && errno == EWOULDBLOCK);
    CHECK(media_eject());
    CHECK(access(iso, F_OK) == 0);

    create_iso_payload(raw);
    CHECK(chmod(raw, 0600) == 0);
    CHECK(media_load(raw));
    status = media_get();
    CHECK(status->kind == MEDIA_KIND_CDRW && status->complete && status->capacity_lba == 64);
    CHECK(status->data_lba == 24 && strcmp(status->label, "LEGACY VOLUME") == 0);
    CHECK(media_eject() && read_version(raw) == 2);
}

static void fixture_le32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8u * i));
}

static void write_legacy_fixture(const char *path, uint8_t version, uint8_t flags, bool corrupt)
{
    uint8_t bytes[CDRW_META_SIZE + 2 * sizeof(uint32_t)] = CDRW_META_MAGIC;
    size_t size = CDRW_META_SIZE;
    bytes[8] = version;
    bytes[10] = flags;
    fixture_le32(bytes + 12, 64);
    if (version >= CDRW_META_VERSION_SESSIONS) {
        fixture_le32(bytes + 16, 24);
        fixture_le32(bytes + 20, 24);
        fixture_le32(bytes + 24, 21);
        fixture_le32(bytes + 28, 2);
        fixture_le32(bytes + 44, version == CDRW_META_VERSION_XA ? CDRW_META_XA_BIT : 0);
        fixture_le32(bytes + 48, 21);
        size += 2 * sizeof(uint32_t);
    }
    fixture_le32(bytes + size - 4, util_crc32(bytes, size - 4) ^ (corrupt ? 1u : 0u));
    char sidecar[MEDIA_PATH_MAX + sizeof(".meta")];
    snprintf(sidecar, sizeof(sidecar), "%s.meta", path);
    int fd = open(sidecar, O_WRONLY | O_TRUNC | O_CREAT, 0600);
    CHECK(fd >= 0 && write(fd, bytes, size) == (ssize_t)size && close(fd) == 0);
}

static void test_legacy_metadata(const char *path, const char *keep_loaded)
{
    CHECK(media_create_blank_offline(path, 64));
    write_legacy_fixture(path, 1, CDRW_META_FLAG_COMPLETE, false);
    CHECK(media_load(path));
    CHECK(media_get()->complete && media_get()->data_lba == 64 && media_get()->session_count == 1);
    CHECK(media_eject());
    write_legacy_fixture(path, 2, CDRW_META_FLAG_FORMATTED | CDRW_META_FLAG_SESSION_OPEN, false);
    CHECK(media_load(path));
    CHECK(media_get()->formatted && media_get()->complete && !media_get()->session_open);
    CHECK(media_eject() && read_version(path) == 2);
    for (uint8_t version = CDRW_META_VERSION_SESSIONS; version <= CDRW_META_VERSION_XA; ++version) {
        write_legacy_fixture(path, version, CDRW_META_FLAG_COMPLETE, false);
        CHECK(media_load(path));
        CHECK(media_get()->complete && media_get()->data_lba == 24 && media_get()->session_count == 2);
        CHECK(media_get()->session_starts[0] == 0 && media_get()->session_starts[1] == 21);
        CHECK(media_get()->session_xa[0] == (version == CDRW_META_VERSION_XA) && !media_get()->session_xa[1]);
        CHECK(media_eject() && read_version(path) == version);
    }
    write_legacy_fixture(path, 2, CDRW_META_FLAG_COMPLETE | CDRW_META_FLAG_REINITIALIZE, false);
    CHECK(media_load(path) && media_operation() == MEDIA_FORMAT_ERROR);
    CHECK(!media_can_write(0, 1));
    CHECK(media_blank() && media_get()->blank && media_eject());

    write_legacy_fixture(path, 2, CDRW_META_FLAG_COMPLETE, true);
    CHECK(media_load(keep_loaded));
    CHECK(!media_load(path) && errno == EINVAL);
    CHECK(media_get()->present && strcmp(media_get()->path, keep_loaded) == 0);
    CHECK(media_eject());
}

static void remove_image(const char *path, bool sidecar)
{
    CHECK(unlink(path) == 0);
    if (sidecar) {
        char meta[MEDIA_PATH_MAX + sizeof(".meta")];
        snprintf(meta, sizeof(meta), "%s.meta", path);
        CHECK(unlink(meta) == 0);
    }
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char dir[MEDIA_PATH_MAX - 32];
    int length = snprintf(dir, sizeof(dir), "%s/phonestick-media-XXXXXX", tmp);
    CHECK(length >= 0 && (size_t)length < sizeof(dir) && mkdtemp(dir) != NULL);
    char large[MEDIA_PATH_MAX], recovery[MEDIA_PATH_MAX], iso[MEDIA_PATH_MAX];
    char raw[MEDIA_PATH_MAX], legacy[MEDIA_PATH_MAX];
    snprintf(large, sizeof(large), "%s/large.cdr", dir);
    snprintf(recovery, sizeof(recovery), "%s/recover.CDR", dir);
    snprintf(iso, sizeof(iso), "%s/readonly.ISO", dir);
    snprintf(raw, sizeof(raw), "%s/import.cdr", dir);
    snprintf(legacy, sizeof(legacy), "%s/legacy.cdr", dir);
    CHECK(media_init());
    test_full_capacity(large);
    test_crash_recovery(recovery);
    test_iso_and_import(iso, raw);
    test_legacy_metadata(legacy, iso);
    media_shutdown();
    remove_image(large, true);
    remove_image(recovery, true);
    remove_image(iso, false);
    remove_image(raw, true);
    remove_image(legacy, true);
    CHECK(rmdir(dir) == 0);
    puts("media tests passed");
    return 0;
}
