#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "media.h"
#include "scsi.h"
#include "util.h"

static media_status_t g_media;
static media_operation_t g_operation;
static bool g_finalize;

const media_status_t *media_get(void) { return &g_media; }
bool media_is_present(void) { return g_media.present; }
bool media_init(void) { return true; }
void media_shutdown(void) {}
bool media_load(const char *p) { (void)p; return true; }
bool media_reload(void) { return true; }
bool media_eject(void) { g_media.present = false; return true; }
bool media_create_blank(const char *p, uint32_t s) { (void)p; (void)s; return true; }
bool media_new_blank(char *p, size_t n) { (void)p; (void)n; return true; }
bool media_can_write(uint32_t l, uint32_t b) { (void)l; (void)b; return g_media.writable; }
bool media_read_blocks(uint32_t l, void *d, uint32_t b) { (void)l; (void)d; (void)b; return true; }
media_write_result_t media_write_sectors(uint32_t lba, const void *src, uint32_t blocks,
                                        uint32_t size, media_sector_mode_t mode)
{
    (void)lba;
    (void)src;
    (void)blocks;
    (void)size;
    (void)mode;
    return MEDIA_WRITE_OK;
}
bool media_blank(void) { return true; }
bool media_format(void) { return true; }
bool media_start_operation(media_operation_t op, uint32_t blocks)
{
    g_operation = op;
    g_media.capacity_lba = blocks ? blocks : g_media.nominal_lba;
    return true;
}
uint16_t media_operation_progress(void) { return 0; }
media_operation_t media_operation(void) { return g_operation; }
void media_step_operation(void)
{
    g_media.formatted = g_media.complete = g_operation == MEDIA_FORMATTING;
    g_media.blank = !g_media.formatted;
    g_media.session_count = g_media.formatted ? 1 : 0;
    g_operation = MEDIA_IDLE;
}
bool media_close_session(bool f) { g_finalize = f; return true; }
bool media_reserve_track(uint32_t l, uint32_t b, bool xa) { (void)l; (void)b; (void)xa; return true; }
bool media_sync(void) { return true; }
bool media_save_meta(void) { return true; }
uint32_t media_default_capacity_lba(void) { return 358400; }

static void reset_media(void)
{
    memset(&g_media, 0, sizeof(g_media));
    g_media.present = true;
    g_media.writable = true;
    g_media.kind = MEDIA_KIND_CDRW;
    g_media.nominal_lba = g_media.capacity_lba = 358400;
    g_operation = MEDIA_IDLE;
    g_media.data_lba = 0;
    g_media.nwa = 0;
    g_media.blank = true;
    g_media.generation = 1;
    util_safe_copy(g_media.name, sizeof(g_media.name), "TESTDISC");
    util_safe_copy(g_media.path, sizeof(g_media.path), "/discs/TESTDISC.CDR");
    scsi_init();
}

static void test_inquiry(void)
{
    reset_media();
    uint8_t cdb[16] = {0x12, 0, 0, 0, 36, 0};
    uint8_t buf[512];
    int32_t n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 36);
    assert((buf[0] & 0x1F) == 5);           /* CD-ROM peripheral */
    assert(buf[1] & 0x80);                  /* removable */
    assert(memcmp(buf + 8, "PHONESTK", 8) == 0);
    assert(memcmp(buf + 16, "CD-RW USB       ", 16) == 0);

    cdb[1] = 1; cdb[2] = 0x00; cdb[3] = 0; cdb[4] = 64;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 7 && buf[1] == 0 && util_be16(buf + 2) == 3);
    assert(memcmp(buf + 4, (uint8_t[]){0, 0x80, 0x83}, 3) == 0);

    scsi_set_serial("PHONE1");
    cdb[2] = 0x80;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 10 && util_be16(buf + 2) == 6);
    assert(memcmp(buf + 4, "PHONE1", 6) == 0);
    cdb[2] = 0x83;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 22 && util_be16(buf + 2) == 18 && buf[7] == 14);
    assert(memcmp(buf + 8, "PHONESTKPHONE1", 14) == 0);
}

static void test_capacity_and_config(void)
{
    reset_media();
    uint8_t cdb[16] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t buf[512];
    int32_t n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 8);
    assert(util_be32(buf) == 358399);
    assert(util_be32(buf + 4) == 2048);

    memset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x46;
    cdb[7] = 0; cdb[8] = 255;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n > 40);
    assert(util_be16(buf + 6) == 0x000A); /* current profile CD-RW */
    assert(util_be16(buf + 8) == 0x0000); /* first feature must start at offset 8 */
    assert(buf[8 + 2] == 0x03);           /* version 0, persistent+current */
    assert(buf[8 + 3] == 8);              /* profile list length */
    uint32_t data_len = util_be32(buf);
    assert(data_len + 4 == (uint32_t)n);
    /* Profile list: 0000h followed by CD-RW 000A and CD-ROM 0008. */
    assert(util_be16(buf + 8) == 0x0000);
    assert(util_be16(buf + 12) == 0x000A);
    assert(buf[14] & 1);
    assert(util_be16(buf + 16) == 0x0008);

    /* ISO media must report CD-ROM current and write-protected. */
    g_media.kind = MEDIA_KIND_ISO;
    g_media.writable = false;
    g_media.write_protected = true;
    g_media.blank = false;
    g_media.complete = true;
    g_media.session_count = 1;
    g_media.data_lba = 1000;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n > 40);
    assert(util_be16(buf + 6) == 0x0008);
}

static void test_disc_and_toc(void)
{
    reset_media();
    uint8_t cdb[16] = {0x51, 0, 0, 0, 0, 0, 0, 0, 36, 0};
    uint8_t buf[512];
    int32_t n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 36);                    /* blank CD-RW: ATIP fields present */
    assert(util_be16(buf) == 32);
    assert((buf[2] & 0x03) == 0);       /* blank */
    assert((buf[2] & 0x10) != 0);       /* erasable */
    assert(buf[3] == 1);

    g_media.blank = false;
    g_media.complete = true;
    g_media.session_count = 1;
    g_media.data_lba = 100;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert((buf[2] & 0x03) == 2);       /* complete */
    assert(((buf[2] >> 2) & 3) == 3);   /* last session complete */

    memset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x43;
    cdb[8] = 255;
    cdb[2] = 0; /* format 0, LBA */
    cdb[6] = 0;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 20);
    assert(buf[2] == 1 && buf[3] == 1);
    assert(buf[6] == 1);
    assert(util_be32(buf + 8) == 0);
    assert(buf[14] == 0xAA);
    assert(util_be32(buf + 16) == 100);

    /* MSF form: 00:02:00 for track 1. */
    cdb[1] = 0x02;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 20);
    assert(buf[8] == 0 && buf[9] == 0 && buf[10] == 2 && buf[11] == 0);

    /* Format 2 raw TOC. */
    cdb[1] = 0;
    cdb[2] = 2;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 48);
    assert(buf[7] == 0xA0);
    assert(buf[4 + 33 + 3] == 1);  /* track 1 POINT */
    assert(buf[4 + 33 + 8] == 0);  /* start 00:02:00 */
    assert(buf[4 + 33 + 9] == 2);

    /* Format 4 ATIP: required by ImgBurn for "Getting MID". */
    cdb[2] = 4;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 32);
    assert(util_be16(buf) == 30);
    assert(buf[4] == 0xC1);              /* 2x OPC reference for standard CD-RW */
    assert(buf[6] == 0xC4);              /* standard CD-RW, A1 Valid */
    assert(buf[16] == 0x02 && buf[18] == 0x80); /* Orange Book III vol. 1: 1x..4x */
    assert(memcmp(buf + 8, (uint8_t[]){97, 26, 50}, 3) == 0);
    assert(memcmp(buf + 12, (uint8_t[]){79, 40, 50}, 3) == 0);
    g_media.capacity_lba = 295264;        /* formatting preserves nominal ATIP */
    cdb[1] = 2; cdb[8] = 26;             /* captured 43 02 04 ... 1a */
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 26 && util_be16(buf) == 30);
    assert(buf[16] == 0x02 && memcmp(buf + 12, (uint8_t[]){79, 40, 50}, 3) == 0);
    cdb[1] = 0; cdb[8] = 32;             /* captured 43 00 04 ... 20 */
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 32 && buf[16] == 0x02);

    /* Format 3 PMA should be a harmless empty response. */
    cdb[2] = 3;
    n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 4 && buf[1] == 2);
}

static void test_track_info(void)
{
    reset_media();
    g_media.blank = false;
    g_media.data_lba = 120;
    g_media.nwa = 120;
    g_media.session_open = true;
    g_media.session_count = 1;
    uint8_t cdb[16] = {0x52, 0, 0, 0, 0, 0, 0, 0, 36, 0};
    uint8_t buf[512];
    int32_t n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 36);
    assert(util_be16(buf) == 34);
    assert(buf[2] == 1 && buf[3] == 1);
    assert(buf[6] == 1); /* Mode 1 */
    assert(buf[7] & 1);  /* NWA valid */
    assert(util_be32(buf + 12) == 120);
    assert(util_be32(buf + 16) == 358400 - 120);
}

static void test_mode_sense(void)
{
    reset_media();
    const uint8_t page[36] = {
        0x2A, 34, 7, 2, 0x50, 0, 0x29, 0, /* multisession + XA Form 1 */
        0x02, 0xC0, 0, 0, 0, 2, 0x02, 0xC0,
        0, 0, 0x02, 0xC0, 0x02, 0xC0, 0, 0,
        0, 0, 0, 0, 0x02, 0xC0, 0, 1, 0, 0, 0x02, 0xC0
    };
    uint8_t cdb[16] = {0x1A, 0, 0x2A, 0, 128};
    uint8_t buf[160];
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 40 && buf[0] == 39);
    assert(memcmp(buf + 4, page, sizeof(page)) == 0);

    /* Replay the five allocation lengths from the Windows capture. */
    uint16_t allocations[] = {40, 0xFFF0, 16, 38, 44};
    cdb[0] = 0x5A; cdb[4] = 0;
    for (size_t i = 0; i < sizeof(allocations) / sizeof(allocations[0]); i++) {
        cdb[1] = allocations[i] == 44 ? 0 : 8;
        util_put_be16(cdb + 7, allocations[i]);
        int32_t n = allocations[i] < 44 ? allocations[i] : 44;
        memset(buf, 0xA5, sizeof(buf));
        assert(scsi_in_command(cdb, buf, sizeof(buf)) == n && util_be16(buf) == 42);
        assert(memcmp(buf + 8, page, n - 8) == 0 && buf[n] == 0xA5);
    }
    cdb[2] = 0x6A; /* changeable mask: page 2Ah is read-only */
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 44);
    assert(buf[9] == 34 && memcmp(buf + 10, (uint8_t[34]){0}, 34) == 0);
    cdb[2] = 0x3F;
    cdb[8] = sizeof(buf);
    int32_t n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n == 144 && util_be16(buf) == 142);
    assert(memcmp(buf + 92, page, sizeof(page)) == 0 && buf[128] == 0x30);

    uint8_t cav[16] = {0x46, 2, 0, 0x27, [8] = 16};
    assert(scsi_in_command(cav, buf, sizeof(buf)) == 8); /* no CAV write feature */
}

static void test_get_performance(void)
{
    reset_media();
    /* Distinct GET PERFORMANCE CDBs from the capture. Max counts are BE16. */
    const uint8_t queries[][16] = {
        {0xAC, 0x14, [9] = 200}, {0xAC, 0, [9] = 200, 3},
        {0xAC, 0, [9] = 32, 3}, {0xAC, 0x14, [9] = 10}, {0xAC, 0x10, [9] = 10}
    };
    uint8_t buf[25];
    uint8_t cdb[16];
    for (size_t i = 0; i < sizeof(queries) / sizeof(queries[0]); i++) {
        memcpy(cdb, queries[i], sizeof(cdb));
        uint8_t expected[24] = {[3] = 20, [22] = 2, 0xC0};
        if (cdb[10] == 3) {
            util_put_be32(expected + 12, 358399);
            util_put_be32(expected + 16, 704);
        } else {
            expected[4] = cdb[1] == 0x14 ? 2 : 0;
            util_put_be32(expected + 12, 704);
            util_put_be32(expected + 16, 358399);
        }
        assert(scsi_in_command(cdb, NULL, 0) == 0);
        for (int cap = 0; cap <= 24; cap++) {
            memset(buf, 0xA5, sizeof(buf));
            assert(scsi_in_command(cdb, buf, cap) == cap && buf[cap] == 0xA5);
            assert(memcmp(buf, expected, cap) == 0);
        }
        cdb[9] = 0;
        memset(buf, 0xA5, sizeof(buf));
        assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && buf[8] == 0xA5);
        assert(memcmp(buf, expected, 8) == 0); /* full available length remains 20 */
        cdb[8] = 1; /* max=256 */
        util_put_be32(cdb + 2, UINT32_MAX); /* nominal and type 03h ignore Starting LBA */
        assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && memcmp(buf, expected, 24) == 0);
    }
    for (int except = 1; except <= 2; except++) {
        cdb[1] = 0x14 | except;
        assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && buf[4] == 3 && util_be32(buf) == 4);
    }
    cdb[1] = 0x17;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) < 0 && scsi_get_sense()->asc == 0x24);
    cdb[1] = 0; /* reserved tolerance for type 00h */
    assert(scsi_in_command(cdb, buf, sizeof(buf)) < 0 && scsi_get_sense()->asc == 0x24);
    cdb[10] = 0xFF;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) < 0 && scsi_get_sense()->asc == 0x24);

    g_media.blank = false;
    g_media.data_lba = 726; /* closed Mastered session on appendable media */
    memcpy(cdb, queries[0], sizeof(cdb));
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 16) == 358399);
    cdb[1] = 0x10;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 16) == 725);
    cdb[1] = 0; cdb[10] = 3;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 12) == 725);
    g_media.formatted = true; g_media.capacity_lba = 295264;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 12) == 295263);
    cdb[1] = 0x14; cdb[10] = 0;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 16) == 295263);
    g_media.write_protected = true;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && util_be32(buf) == 4);
    g_media.writable = false; g_media.kind = MEDIA_KIND_ISO;
    cdb[1] = 0; cdb[10] = 3;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 20) == 704);
    cdb[1] = 0x14; cdb[10] = 0;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && buf[4] == 2 && util_be32(buf) == 4);
    g_media.present = false; /* fastest supported medium when the tray is empty */
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 16) == 358399);
    cdb[1] = 0; cdb[10] = 3;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 24 && util_be32(buf + 12) == 358399);
}

static void test_set_speed(void)
{
    reset_media();
    uint8_t speed[16] = {0xBB, 0, 2, 0xC0, 0xFF, 0xFF}; /* captured SET CD SPEED */
    uint8_t streaming[16] = {0xB6, [10] = 28};
    uint8_t params[28] = { /* captured SET STREAMING, full disc, both rates 704 kB/1000 ms */
        [8] = 0xFF, 0xFF, 0xFF, 0xFF, [14] = 2, 0xC0, [18] = 3, 0xE8,
        [22] = 2, 0xC0, [26] = 3, 0xE8
    };
    assert(scsi_out_command(streaming, params, sizeof(params)) == 0);
    assert(scsi_in_command(speed, NULL, 0) == 0);
    util_put_be16(speed + 2, 0xFFFF); util_put_be16(speed + 4, 176);
    assert(scsi_in_command(speed, NULL, 0) == 0);
    speed[1] = 1; /* pure CAV */
    assert(scsi_in_command(speed, NULL, 0) < 0 && scsi_get_sense()->asc == 0x24);
    params[0] = 2; /* Exact */
    assert(scsi_out_command(streaming, params, sizeof(params)) == 0);
    util_put_be32(params + 20, 176);
    assert(scsi_out_command(streaming, params, sizeof(params)) < 0 && scsi_get_sense()->asc == 0x26);
    params[0] = 0;
    assert(scsi_out_command(streaming, params, sizeof(params)) == 0);
    params[0] = 8; /* pure CAV */
    assert(scsi_out_command(streaming, params, sizeof(params)) < 0 && scsi_get_sense()->asc == 0x26);
    params[0] |= 4; /* RDD ignores the remaining descriptor fields */
    assert(scsi_out_command(streaming, params, sizeof(params)) == 0);
    assert(scsi_out_command(streaming, params, 27) < 0 && scsi_get_sense()->asc == 0x1A);
    streaming[10] = 0;
    assert(scsi_in_command(streaming, NULL, 0) == 0);
    uint8_t mode[16] = {0x5A, 0, 0x2A, [8] = 44};
    uint8_t buf[44];
    assert(scsi_in_command(mode, buf, sizeof(buf)) == 44);
    assert(util_be16(buf + 22) == 704 && util_be16(buf + 28) == 704 && util_be16(buf + 36) == 704);
    uint8_t performance[16] = {0xAC, 0, [9] = 32, 3};
    assert(scsi_in_command(performance, buf, sizeof(buf)) == 24);
    assert(util_be32(buf + 16) == 704 && util_be32(buf + 20) == 704);
}

static void test_config_during_ua(void)
{
    reset_media();
    scsi_notify_media_change(true);
    uint8_t cdb[16] = {0x46, 0, 0, 0, 0, 0, 0, 0, 255, 0};
    uint8_t buf[512];
    int32_t n = scsi_in_command(cdb, buf, sizeof(buf));
    assert(n > 8);
    assert(util_be16(buf + 6) == 0x000A);
}

static void test_write_params_and_ua(void)
{
    reset_media();
    uint8_t cdb[16] = {0x2A, 0, 0, 0, 0, 0, 0, 0, 2, 0};
    uint32_t lba = 0, blocks = 0, src = 0;
    bool discard = false;
    bool ok = scsi_write_params(cdb, 4096, &lba, &blocks, &src, &discard);
    assert(ok && !discard && lba == 0 && blocks == 2 && src == 2048);

    g_media.writable = false;
    ok = scsi_write_params(cdb, 4096, &lba, &blocks, &src, &discard);
    assert(!ok);
    const scsi_sense_t *s = scsi_get_sense();
    assert(s->key == 0x07 && s->asc == 0x27);

    g_media.writable = true;
    /* A write wholly beyond the user area (lead-in/lead-out) is consumed
       and returned GOOD so a burn session can continue. */
    uint8_t high[16] = {0x2A, 0, 0xFF, 0xFF, 0xFF, 0x6A, 0, 0, 1, 0};
    ok = scsi_write_params(high, 2048, &lba, &blocks, &src, &discard);
    assert(ok && discard && blocks == 1);

    scsi_notify_media_change(true);
    uint8_t tcdb[16] = {0x00};
    assert(scsi_in_command(tcdb, NULL, 0) < 0);
    s = scsi_get_sense();
    assert(s->key == 0x06 && s->asc == 0x28);
    uint8_t rcdb[16] = {0x03, 0, 0, 0, 18, 0};
    uint8_t buf[32];
    assert(scsi_in_command(rcdb, buf, sizeof(buf)) == 18);
    assert(buf[2] == 0x06 && buf[12] == 0x28);
    assert(scsi_in_command(tcdb, NULL, 0) == 0);
}

static void test_event(void)
{
    reset_media();
    scsi_notify_media_change(true);
    uint8_t cdb[16] = {0x4A, 1, 0, 0, 0x40, 0, 0, 0, 8, 0};
    uint8_t buf[32];
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && buf[2] == 6);
    cdb[4] = 0x10;
    cdb[8] = 4;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 4 && buf[2] == 4);
    cdb[8] = 8;
    assert(scsi_in_command(cdb, NULL, 0) == 0);
    memset(buf, 0xAB, sizeof(buf));
    assert(scsi_in_command(cdb, buf, 4) == 4 && buf[4] == 0xAB);
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8);
    assert(util_be16(buf) == 6 && buf[2] == 4 && buf[3] == 0x5E);
    assert(buf[4] == 2 && buf[5] == 2);
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && buf[4] == 0);
}

static void check_format_capacity(uint8_t type, uint32_t current, uint32_t sequential, uint32_t packet)
{
    uint8_t cdb[16] = {0x23, [8] = 0xFF};
    uint8_t full[32], buf[32];
    int32_t len = scsi_in_command(cdb, full, sizeof(full));
    assert(len == (packet ? 28 : 12) && util_be32(full) == (uint32_t)len - 4);
    assert(util_be32(full + 4) == current);
    assert(util_be32(full + 8) == (((uint32_t)type << 24) | 2048));
    if (packet) {
        assert(util_be32(full + 12) == sequential && util_be32(full + 16) == 2048); /* 00h */
        assert(util_be32(full + 20) == packet && util_be32(full + 24) == 0x40000020); /* 10h */
    }
    /* Short Windows probes see the same header and prefix as the full response. */
    for (int32_t n = 0; n <= len; ++n) {
        cdb[8] = (uint8_t)n;
        memset(buf, 0xAB, sizeof(buf));
        assert(scsi_in_command(cdb, buf, sizeof(buf)) == n);
        assert(memcmp(buf, full, n) == 0 && buf[n] == 0xAB);
        cdb[8] = 0xFF;
        memset(buf, 0xAB, sizeof(buf));
        assert(scsi_in_command(cdb, buf, n) == n);
        assert(memcmp(buf, full, n) == 0 && buf[n] == 0xAB);
    }
}

static void test_format_capacity(void)
{
    reset_media();
    check_format_capacity(1, 358400, 358400, 295264); /* Explorer blank-disc capacity */
    g_media.write_protected = true;
    check_format_capacity(1, 358400, 0, 0);
    g_media.present = false;
    g_media.write_protected = false;
    g_media.capacity_lba = g_media.nominal_lba = 4096; /* stale capacity of the ejected disc */
    check_format_capacity(3, 358400, 0, 0);

    reset_media();
    g_media.nominal_lba = g_media.capacity_lba = 65;
    check_format_capacity(1, 65, 65, 64); /* two full packets */
    g_media.nominal_lba = g_media.capacity_lba = 31;
    check_format_capacity(1, 31, 0, 0); /* too small for a packet format */

    reset_media();
    g_media.blank = false;
    g_media.session_count = 1;
    g_media.session_open = true;
    check_format_capacity(3, 358400, 358400, 295264); /* reservation only */
    g_media.data_lba = g_media.nwa = 726;
    check_format_capacity(3, 358400, 358400, 295264); /* no lead-out yet */
    g_media.session_open = false;
    check_format_capacity(2, 726, 358400, 295264);
    g_media.session_count = 2;
    g_media.track_start = g_media.session_starts[1] = 726;
    g_media.session_open = true;
    g_media.data_lba = g_media.nwa = 1430;
    check_format_capacity(2, 726, 358400, 295264);
    g_media.session_open = false;
    check_format_capacity(2, 1430, 358400, 295264);
    g_media.complete = true;
    check_format_capacity(2, 1430, 358400, 295264); /* finalized CD-RW can be reformatted */

    uint8_t capacities[16] = {0x23, [8] = 28}, response[28];
    uint8_t format[16] = {0x04, 0x11}, params[12] = {0, 2, 0, 8};
    assert(scsi_in_command(capacities, response, sizeof(response)) == 28);
    memcpy(params + 4, response + 12, 8); /* replay the advertised 00h */
    assert(scsi_out_command(format, params, sizeof(params)) < 0);
    assert(scsi_get_sense()->key == 5 && scsi_get_sense()->asc == 0x26 && g_operation == MEDIA_IDLE);
    memcpy(params + 4, response + 20, 8);
    params[8] = 0; /* even with otherwise valid packet-format parameters */
    assert(scsi_out_command(format, params, sizeof(params)) < 0);
    assert(scsi_get_sense()->asc == 0x26 && g_operation == MEDIA_IDLE && !g_media.formatted);

    g_media.writable = false;
    check_format_capacity(2, 1430, 0, 0);
    g_media.writable = true;
    g_media.write_protected = true;
    check_format_capacity(2, 1430, 0, 0);
    g_media.write_protected = false;
    params[8] = 0x40;
    util_put_be32(params + 4, 8192);
    assert(scsi_out_command(format, params, sizeof(params)) == 0);
    scsi_task(); /* IMMED reports the new capacity once the operation completes. */
    check_format_capacity(2, 8192, 358400, 295264);
    g_media.write_protected = true;
    check_format_capacity(2, 8192, 0, 0);

    reset_media();
    g_media.kind = MEDIA_KIND_ISO;
    g_media.blank = false;
    g_media.complete = true;
    g_media.writable = false;
    g_media.write_protected = true;
    g_media.session_count = 1;
    g_media.nominal_lba = g_media.capacity_lba = g_media.data_lba = 1430;
    check_format_capacity(2, 1430, 0, 0);
}

/* Windows sizes its MMC cache at startup, then requests current features
   after media changes and probes individual features with short reads. */
static void test_config_requests(void)
{
    reset_media();
    uint8_t cdb[16] = {0x46, 0, 0, 0, 0, 0, 0, 1, 0};
    uint8_t buf[256];
    int32_t total = scsi_in_command(cdb, buf, sizeof(buf));
    g_media.present = false;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == total && util_be16(buf + 6) == 0);
    cdb[1] = 2;
    cdb[8] = 12;
    cdb[7] = 0;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 12);
    assert(util_be32(buf) == 16 && buf[11] == 8);
    cdb[8] = 0xFF;
    cdb[3] = 0x2E;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 16);
    assert(util_be16(buf + 8) == 0x2E && !(buf[10] & 1));
    g_media.present = true;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 16);
    assert((buf[10] & 1) && buf[12] == 0x22);
    cdb[3] = 0x22; /* Unsupported feature between supported descriptors. */
    assert(scsi_in_command(cdb, buf, sizeof(buf)) == 8 && util_be32(buf) == 4);
    for (int formatted = 0; formatted <= 1; formatted++) {
        g_media.formatted = formatted;
        g_media.blank = !formatted;
        g_media.complete = formatted;
        cdb[1] = 1;
        cdb[3] = 0;
        int32_t len = scsi_in_command(cdb, buf, sizeof(buf));
        bool incremental = false, overwrite = false;
        for (int i = 8; i < len; i += 4 + buf[i + 3]) {
            assert(buf[i + 2] & 1);
            uint16_t feature = util_be16(buf + i);
            if (feature == 0x21) incremental = true;
            if (feature == 0x26) overwrite = true;
            if (feature == 0x10) assert(util_be16(buf + i + 8) == (formatted ? 32 : 1));
        }
        assert(incremental == !formatted && overwrite == formatted);
    }
    cdb[1] = 3;
    assert(scsi_in_command(cdb, buf, sizeof(buf)) < 0);
}

static void test_write_page_roundtrip(void)
{
    reset_media();
    uint8_t sense[16] = {0x5A, 0, 5, 0, 0, 0, 0, 0, 128};
    uint8_t select[16] = {0x55, 0x10};
    uint8_t buf[128];
    uint8_t params[69] = {0};
    assert(scsi_in_command(sense, buf, sizeof(buf)) == 60);
    assert(util_be32(buf + 8 + 10) == 32 && util_be16(buf + 8 + 14) == 150);
    params[7] = 8; /* skip a mode parameter block descriptor */
    memcpy(params + 16, buf + 8, 52);
    params[18] = 0x41; /* TAO */
    params[19] = 0xC4; /* multisession, data track */
    util_put_be16(select + 7, 68);
    assert(scsi_out_command(select, params, 68) == 0);
    assert(scsi_out_command(select, params, 67) < 0 && scsi_get_sense()->asc == 0x1A);
    assert(scsi_in_command(select, NULL, 0) < 0 && scsi_get_sense()->asc == 0x1A);
    assert(scsi_in_command(sense, buf, sizeof(buf)) == 60);
    assert(buf[10] == 0x41 && buf[11] == 0xC4);
    params[18] = 0x42;
    util_put_be16(select + 7, 69);
    assert(scsi_out_command(select, params, 69) < 0); /* truncated next page */
    assert(scsi_in_command(sense, buf, sizeof(buf)) == 60 && buf[10] == 0x41);
    sense[2] = 0x85; /* defaults survive MODE SELECT */
    assert(scsi_in_command(sense, buf, sizeof(buf)) == 60 && buf[10] == 0x40);
}

static void test_recording_formats(void)
{
    reset_media();
    uint8_t config[16] = {0x46, 2, 0, 0x21, [8] = 20};
    uint8_t buf[60];
    assert(scsi_in_command(config, buf, sizeof(buf)) == 20 && util_be16(buf + 12) == 0x0D00);
    config[3] = 0x2D;
    assert(scsi_in_command(config, buf, sizeof(buf)) == 16 && util_be16(buf + 14) == 0x0D00);
    uint8_t sense[16] = {0x5A, 0, 5, [8] = 60};
    uint8_t select[16] = {0x55, 0x10, [8] = 60};
    uint8_t page[60] = {[8] = 5, 50, 0x41, 0xC4, 10, [16] = 0x20};
    assert(scsi_out_command(select, page, sizeof(page)) == 0);
    for (unsigned block = 0; block <= 3; ++block) {
        page[10] = 0x43; page[11] = 5; page[12] = block; page[16] = 0;
        assert(scsi_out_command(select, page, sizeof(page)) < 0);
        assert(scsi_get_sense()->key == 5 && scsi_get_sense()->asc == 0x26);
        page[10] = 0x41;
        assert(scsi_out_command(select, page, sizeof(page)) < 0);
    }
    const uint8_t invalid[][4] = {
        {1, 0, 8, 0}, {1, 4, 9, 0x20}, {1, 4, 12, 0x20}, {1, 4, 13, 0x20},
        {1, 4, 8, 0x20}, {1, 4, 10, 0}, {1, 4, 10, 0x10}, {3, 4, 10, 0x20},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        memcpy(page + 10, invalid[i], 3);
        page[16] = invalid[i][3];
        assert(scsi_out_command(select, page, sizeof(page)) < 0 && scsi_get_sense()->asc == 0x26);
    }
    assert(scsi_in_command(sense, buf, sizeof(buf)) == 60);
    assert(buf[10] == 0x41 && buf[11] == 0xC4 && buf[12] == 10 && buf[16] == 0x20);
    memcpy(page, buf, sizeof(page));
    memset(page, 0, 8);
    page[58] = 0x20; /* Form 2 submode contradicts a cooked Form 1 page */
    assert(scsi_out_command(select, page, sizeof(page)) < 0);

    /* cdrecord supplies the actual track format in a cue sheet for SAO. */
    memset(page + 10, 0, 50);
    page[10] = 2;
    assert(scsi_out_command(select, page, sizeof(page)) == 0);
    uint8_t write[16] = {0x2A, [8] = 1};
    uint32_t lba, blocks, size;
    bool discard;
    assert(!scsi_write_params(write, 2048, &lba, &blocks, &size, &discard));
    uint8_t cue_cmd[16] = {0x5D, [8] = 24};
    uint8_t cue[] = {0x41, 0, 0, 0x14, 0, 0, 0, 0,
                     0x41, 1, 1, 0x10, 0, 0, 2, 0,
                     0x41, 0xAA, 1, 0x14, 0, 0, 5, 0};
    cue[8] = 0x01;
    assert(scsi_out_command(cue_cmd, cue, sizeof(cue)) < 0);
    cue[8] = 0x41;
    assert(scsi_out_command(cue_cmd, cue, sizeof(cue) - 8) < 0 && scsi_get_sense()->asc == 0x1A);
    assert(scsi_out_command(cue_cmd, cue, sizeof(cue)) == 0);
    assert(scsi_write_params(write, 2048, &lba, &blocks, &size, &discard));
    assert(!scsi_write_params(write, 2352, &lba, &blocks, &size, &discard));
    page[11] = 4; page[12] = 8; /* explicit Mode 1 SAO */
    assert(scsi_out_command(select, page, sizeof(page)) == 0);
    assert(scsi_write_params(write, 2048, &lba, &blocks, &size, &discard));
}

static void test_format_to_packet_write(void)
{
    reset_media();
    uint8_t buf[64];
    uint8_t track[16] = {0x52, 1, 0, 0, 0, 1, 0, 0, 48};
    uint8_t read[16] = {0x28, 0, 0, 0, 0, 0, 0, 0, 1};
    uint32_t lba, blocks, size;
    bool discard;
    assert(!scsi_read_params(read, &lba, &blocks) && scsi_get_sense()->asc == 0x21);
    assert(scsi_in_command(track, buf, sizeof(buf)) == 48);
    assert(util_be32(buf + 12) == 0 && util_be32(buf + 16) == 358400);
    assert(util_be32(buf + 24) == 358400 && buf[32] == 0 && buf[33] == 0);
    uint8_t format[16] = {0x04, 0x11};
    uint8_t params[12] = {0, 2, 0, 8, 0, 0, 0, 0, 0x40, 0, 0, 32};
    util_put_be32(params + 4, 295264);
    assert(scsi_out_command(format, params, sizeof(params) - 1) < 0);
    params[8] = 0x44; /* Grow Last Session cannot be executed as a full format. */
    assert(scsi_out_command(format, params, sizeof(params)) < 0);
    assert(scsi_get_sense()->asc == 0x26 && g_media.blank && g_operation == MEDIA_IDLE);
    params[8] = 0x40;
    util_put_be32(params + 4, 295265);
    assert(scsi_out_command(format, params, sizeof(params)) < 0 && g_media.blank);
    util_put_be32(params + 4, 295263); /* round up to a full packet */
    assert(scsi_out_command(format, params, sizeof(params)) == 0);
    uint8_t tur[16] = {0};
    uint8_t event[16] = {0x4A, 1, 0, 0, 0x5A, 0, 0, 0, 8};
    assert(scsi_in_command(tur, buf, sizeof(buf)) < 0 && scsi_get_sense()->ascq == 4);
    assert(scsi_in_command(event, buf, sizeof(buf)) == 8 && buf[2] == 6 && buf[4] == 1);
    assert(scsi_in_command(event, buf, sizeof(buf)) == 8 && buf[4] == 0 && buf[5] == 2);
    scsi_task();
    assert(scsi_in_command(tur, buf, sizeof(buf)) == 0);
    event[4] = 0x10; /* media-only poll cannot consume an operational event */
    assert(scsi_in_command(event, buf, sizeof(buf)) == 8 && buf[2] == 4 && buf[4] == 0);
    event[4] = 0x5A;
    assert(scsi_in_command(event, buf, sizeof(buf)) == 8 && buf[2] == 1 && buf[4] == 2);
    assert(util_be16(buf + 6) == 1);
    assert(scsi_in_command(event, buf, sizeof(buf)) == 8 && buf[2] == 6 && buf[4] == 0);
    check_format_capacity(2, 295264, 358400, 295264);
    uint8_t disc[16] = {0x51, 0, 0, 0, 0, 0, 0, 0, 36};
    assert(scsi_in_command(disc, buf, sizeof(buf)) == 34 && buf[2] == 0x1E);
    uint8_t structure[16] = {0xAD};
    assert(scsi_in_command(structure, buf, sizeof(buf)) < 0 && scsi_get_sense()->asc == 0x24);
    uint8_t toc[16] = {0x43, [8] = 48};
    assert(scsi_in_command(toc, buf, sizeof(buf)) < 0);
    for (int i = 0; i < 2; i++) {
        track[1] = i; /* LBA and track-number queries agree */
        assert(scsi_in_command(track, buf, sizeof(buf)) == 36 && util_be16(buf) == 34);
        assert(buf[6] == 0xB1 && buf[7] == 2);
        assert(util_be32(buf + 20) == 32 && util_be32(buf + 24) == 295264);
    }
    uint8_t write[16] = {0x2A, 0, 0, 0, 1, 0, 0, 0, 32};
    assert(scsi_write_params(write, 32 * 2048, &lba, &blocks, &size, &discard));
    assert(!discard && lba == 256 && size == 2048 && blocks == 32);
    util_put_be32(write + 2, g_media.capacity_lba);
    assert(!scsi_write_params(write, 32 * 2048, &lba, &blocks, &size, &discard));
    assert(!discard && scsi_get_sense()->asc == 0x21);
    g_media.data_lba = 288;
    assert(scsi_in_command(track, buf, sizeof(buf)) == 36 && buf[6] == 0xB1);
    toc[6] = 0xAA;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 12 && buf[6] == 0xAA);
    assert(util_be32(buf + 8) == 359336);
    util_put_be32(read + 2, 0xFFFFFFFE);
    assert(scsi_read_params(read, &lba, &blocks) && lba == 0xFFFFFFFE);
}

/* Post-insertion CDBs from the 726-sector Mastered session. */
static void test_appendable_disc_queries(void)
{
    reset_media();
    g_media.blank = false;
    g_media.session_count = 1;
    g_media.data_lba = g_media.nwa = 726;
    uint8_t buf[256];
    uint8_t disc[16] = {0x51, [7] = 1};
    assert(scsi_in_command(disc, buf, sizeof(buf)) == 34);
    assert(util_be16(buf) == 32 && buf[2] == 0x11);
    assert(buf[3] == 1 && buf[4] == 2 && buf[5] == 2 && buf[6] == 2);
    assert(util_be32(buf + 16) != UINT32_MAX && util_be32(buf + 20) != UINT32_MAX);
    uint8_t cap[16] = {0x25};
    assert(scsi_in_command(cap, buf, sizeof(buf)) == 8 && util_be32(buf) == 725);
    uint8_t mode[16] = {0x5A, 0, 0x2A, [8] = 64};
    assert(scsi_in_command(mode, buf, sizeof(buf)) > 12 && (buf[12] & 0x40));
    uint8_t track[16] = {0x52, 1, 0, 0, 0, 1, 0, 0, 36};
    assert(scsi_in_command(track, buf, sizeof(buf)) == 36);
    assert(buf[2] == 1 && buf[3] == 1 && buf[7] == 2);
    assert(util_be32(buf + 16) == 0 && util_be32(buf + 24) == 726 && util_be32(buf + 28) == 725);
    for (int i = 0; i < 4; i++) {
        const uint8_t type[] = {1, 1, 2, 0};
        const uint32_t selector[] = {2, 0xFF, 2, 726};
        track[1] = type[i];
        util_put_be32(track + 2, selector[i]);
        assert(scsi_in_command(track, buf, sizeof(buf)) == 36);
        assert(buf[2] == 2 && buf[3] == 2 && buf[7] == 1);
        assert(util_be32(buf + 8) == 726 && util_be32(buf + 12) == 726);
        assert(util_be32(buf + 16) == 357674 && (buf[6] & 0x40));
    }
    uint8_t toc[16] = {0x43, [8] = sizeof(buf) - 1};
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 20);
    assert(buf[3] == 1 && buf[5] == 0x14 && buf[14] == 0xAA && util_be32(buf + 16) == 726);
    g_media.session_count = 2;
    g_media.session_starts[1] = g_media.track_start = 726;
    g_media.data_lba = g_media.nwa = 926;
    toc[2] = 1;
    g_media.session_open = true;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 12 && buf[6] == 1);
    assert(util_be32(buf + 8) == 0); /* open session 2 is not importable yet */
    g_media.session_open = false;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 12 && buf[6] == 2);
    assert(util_be32(buf + 8) == 726);
    toc[2] = 0; toc[6] = 2;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 20 && buf[6] == 2);
    assert(util_be32(buf + 8) == 726 && util_be32(buf + 16) == 926);
    toc[2] = 2; toc[6] = 0;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 125);
    assert(buf[2] == 1 && buf[3] == 2);
    const uint8_t *b0 = buf + 4 + 4 * 11;
    assert(b0[0] == 1 && b0[1] == 0x54 && b0[2] == 0 && b0[3] == 0xB0);
    assert(b0[4] == 0 && b0[5] == 11 && b0[6] == 51);
    assert(b0[11 + 3] == 0xC0 && b0[11 + 4] == 0xC1); /* mirrors ATIP reference speed */
    assert(buf[4 + 6 * 11] == 2 && buf[4 + 6 * 11 + 8] == 2);
    toc[6] = 2;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 59);
    assert(buf[4] == 2 && buf[4 + 3 * 11 + 3] == 2);
    /* All 99 sessions fit a two-byte length even if only a header was requested. */
    g_media.session_count = MEDIA_MAX_SESSIONS;
    for (uint8_t i = 1; i < MEDIA_MAX_SESSIONS; i++) g_media.session_starts[i] = 10 * i;
    g_media.nwa = g_media.data_lba = 990;
    toc[6] = 0; toc[8] = 4;
    memset(buf, 0xAB, sizeof(buf));
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 4 && buf[4] == 0xAB);
    assert(buf[3] == 99 && util_be16(buf) == 2 + 99 * 5 * 11);
    uint8_t full[SCSI_MAX_IN_RESPONSE + 1];
    memset(full, 0xAB, sizeof(full));
    util_put_be16(toc + 7, SCSI_MAX_IN_RESPONSE);
    int32_t len = scsi_in_command(toc, full, SCSI_MAX_IN_RESPONSE);
    assert(len == util_be16(buf) + 2);
    assert(memcmp(full, buf, 4) == 0 && full[len] == 0xAB);
}

static void test_selected_multisession_close(void)
{
    reset_media();
    g_media.blank = false;
    g_media.session_open = true;
    g_media.session_count = 1;
    g_media.data_lba = g_media.nwa = 726;
    uint8_t close[16] = {0x5B, 0, 2};
    uint8_t select[16] = {0x55, 0x10, [8] = 60};
    uint8_t page[60] = {[8] = 5, [9] = 50, [10] = 1, [12] = 8};
    assert(scsi_in_command(close, NULL, 0) == 0 && !g_finalize);
    page[11] = 0xC4;
    assert(scsi_out_command(select, page, sizeof(page)) == 0);
    assert(scsi_in_command(close, NULL, 0) == 0 && !g_finalize);
    page[11] = 0x04;
    assert(scsi_out_command(select, page, sizeof(page)) == 0);
    assert(scsi_in_command(close, NULL, 0) == 0 && g_finalize);
    g_media.session_open = false;
    assert(scsi_in_command(close, NULL, 0) == 0 && !g_finalize);
}

static void test_short_responses(void)
{
    reset_media();
    static const uint8_t commands[][SCSI_CDB_MAX] = {
        {0x03, [4] = 18},                           /* REQUEST SENSE */
        {0x12, [4] = 36},                           /* INQUIRY */
        {0x12, 1, 0x00, [4] = 64},
        {0x12, 1, 0x80, [4] = 64},
        {0x12, 1, 0x83, [4] = 64},
        {0x25},                                     /* READ CAPACITY */
        {0x3C, [8] = 4},                            /* READ BUFFER */
        {0x4A, 1, [4] = 0x10, [8] = 8},             /* GET EVENT STATUS */
        {0x5C, [8] = 12},                           /* READ BUFFER CAPACITY */
        {0xA4, [9] = 8},                            /* REPORT KEY */
        {0xBD, [9] = 8},                            /* MECHANISM STATUS */
    };
    uint8_t full[64], buf[64];
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i) {
        int32_t size = scsi_in_command(commands[i], full, sizeof(full));
        assert(size > 0 && size < (int32_t)sizeof(buf));
        assert(scsi_in_command(commands[i], NULL, 0) == 0);
        for (int32_t cap = 0; cap <= size; ++cap) {
            memset(buf, 0xAB, sizeof(buf));
            assert(scsi_in_command(commands[i], buf, (uint32_t)cap) == cap);
            assert(memcmp(full, buf, (size_t)cap) == 0 && buf[cap] == 0xAB);
        }
    }
}

static void test_extended_media(void)
{
    reset_media();
    g_media.capacity_lba = g_media.nominal_lba = UINT32_MAX;
    g_media.data_lba = UINT32_MAX;
    g_media.blank = false;
    g_media.complete = g_media.formatted = true;
    g_media.session_count = 1;
    assert(SCSI_MAX_MEDIA_BYTES == (UINT64_C(1) << 43) - 2048u);

    uint8_t buf[64];
    uint8_t capacity[SCSI_CDB_MAX] = {0x25};
    assert(scsi_in_command(capacity, buf, sizeof(buf)) == 8);
    assert(util_be32(buf) == UINT32_MAX - 1 && util_be32(buf + 4) == SCSI_SECTOR_SIZE);

    uint8_t toc[SCSI_CDB_MAX] = {0x43, [8] = sizeof(buf)};
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 20);
    assert(util_be32(buf + 16) == UINT32_MAX);
    toc[1] = 2;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 20);
    assert(memcmp(buf + 16, (uint8_t[]){0, 255, 59, 74}, 4) == 0);
    toc[1] = 0;
    toc[2] = 2;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 48);
    assert(memcmp(buf + 4 + 2 * 11 + 8, (uint8_t[]){255, 59, 74}, 3) == 0);
    toc[2] = 4;
    assert(scsi_in_command(toc, buf, sizeof(buf)) == 32);
    assert(memcmp(buf + 12, (uint8_t[]){99, 59, 74}, 3) == 0);

    uint8_t read[SCSI_CDB_MAX] = {0xA8};
    uint32_t lba, blocks, source_size;
    bool discard;
    util_put_be32(read + 2, UINT32_MAX - 1);
    util_put_be32(read + 6, 1);
    assert(scsi_read_params(read, &lba, &blocks) && lba == UINT32_MAX - 1 && blocks == 1);
    util_put_be32(read + 6, 2);
    assert(!scsi_read_params(read, &lba, &blocks) && scsi_get_sense()->asc == 0x21);
    util_put_be32(read + 2, UINT32_MAX);
    util_put_be32(read + 6, 1);
    assert(!scsi_read_params(read, &lba, &blocks) && scsi_get_sense()->asc == 0x21);
    util_put_be32(read + 2, 0);
    util_put_be32(read + 6, UINT32_MAX / SCSI_SECTOR_SIZE);
    assert(scsi_read_params(read, &lba, &blocks));
    util_put_be32(read + 6, UINT32_MAX / SCSI_SECTOR_SIZE + 1);
    assert(!scsi_read_params(read, &lba, &blocks) && scsi_get_sense()->asc == 0x24);

    uint8_t write[SCSI_CDB_MAX] = {0xAA};
    util_put_be32(write + 2, UINT32_MAX - 1);
    util_put_be32(write + 6, 1);
    assert(scsi_write_params(write, 2048, &lba, &blocks, &source_size, &discard));
    assert(lba == UINT32_MAX - 1 && blocks == 1 && source_size == 2048 && !discard);
    util_put_be32(write + 6, 2);
    assert(!scsi_write_params(write, 4096, &lba, &blocks, &source_size, &discard));
    assert(scsi_get_sense()->asc == 0x21);
    util_put_be32(write + 6, UINT32_MAX / SCSI_SECTOR_SIZE + 1);
    assert(!scsi_write_params(write, 2048, &lba, &blocks, &source_size, &discard));
    assert(scsi_get_sense()->asc == 0x24);

    g_media.kind = MEDIA_KIND_ISO;
    g_media.writable = false;
    g_media.formatted = false;
    assert(scsi_in_command(capacity, buf, sizeof(buf)) == 8);
    assert(util_be32(buf) == UINT32_MAX - 1);

    reset_media();
    g_media.capacity_lba = g_media.nominal_lba = UINT32_MAX;
    uint32_t packet_limit = UINT32_MAX - UINT32_MAX % 32u;
    check_format_capacity(1, UINT32_MAX, UINT32_MAX, packet_limit);
    uint8_t disc[SCSI_CDB_MAX] = {0x51, [8] = sizeof(buf)};
    assert(scsi_in_command(disc, buf, sizeof(buf)) == 36);
    assert(memcmp(buf + 21, (uint8_t[]){99, 59, 74}, 3) == 0);
    uint8_t format[SCSI_CDB_MAX] = {0x04, 0x11};
    uint8_t params[12] = {0, 0, 0, 8, 0, 0, 0, 0, 0x40, 0, 0, 32};
    util_put_be32(params + 4, packet_limit - 1);
    assert(scsi_out_command(format, params, sizeof(params)) == 0);
    assert(g_media.formatted && g_media.capacity_lba == packet_limit);
}

int main(void)
{
    scsi_init();
    test_inquiry();
    test_capacity_and_config();
    test_disc_and_toc();
    test_track_info();
    test_mode_sense();
    test_get_performance();
    test_set_speed();
    test_config_during_ua();
    test_write_params_and_ua();
    test_event();
    test_format_capacity();
    test_config_requests();
    test_write_page_roundtrip();
    test_recording_formats();
    test_format_to_packet_write();
    test_appendable_disc_queries();
    test_selected_multisession_close();
    test_short_responses();
    test_extended_media();
    puts("scsi tests: all passed");
    return 0;
}
