/*
 * Portable SCSI MMC command subset for a CD-RW/CD-ROM.
 * The command parser has no USB or Pico dependencies so it can also be built
 * and exercised by the host-side unit tests.
 */
#include "scsi.h"

#include <stddef.h>
#include <string.h>

#include "debug_log.h"
#include "media.h"
#include "util.h"

#define OP_TEST_UNIT_READY 0x00
#define OP_REQUEST_SENSE 0x03
#define OP_INQUIRY 0x12
#define OP_MODE_SELECT_6 0x15
#define OP_MODE_SENSE_6 0x1A
#define OP_START_STOP_UNIT 0x1B
#define OP_PREVENT_ALLOW 0x1E
#define OP_READ_FORMAT_CAPACITIES 0x23
#define OP_READ_CAPACITY_10 0x25
#define OP_READ_10 0x28
#define OP_WRITE_10 0x2A
#define OP_VERIFY_10 0x2F
#define OP_SYNCHRONIZE_CACHE_10 0x35
#define OP_READ_TOC 0x43
#define OP_READ_HEADER 0x44
#define OP_GET_CONFIGURATION 0x46
#define OP_GET_EVENT_STATUS 0x4A
#define OP_READ_DISC_INFORMATION 0x51
#define OP_READ_TRACK_INFORMATION 0x52
#define OP_RESERVE_TRACK 0x53
#define OP_SEND_OPC 0x54
#define OP_MODE_SELECT_10 0x55
#define OP_MODE_SENSE_10 0x5A
#define OP_CLOSE_TRACK_SESSION 0x5B
#define OP_READ_BUFFER 0x3C
#define OP_READ_BUFFER_CAPACITY 0x5C
#define OP_BLANK 0xA1
#define OP_READ_12 0xA8
#define OP_WRITE_12 0xAA
#define OP_GET_PERFORMANCE 0xAC
#define OP_READ_DISC_STRUCTURE 0xAD
#define OP_VERIFY_12 0xAF
#define OP_SET_STREAMING 0xB6
#define OP_SET_CD_SPEED 0xBB
#define OP_MECHANISM_STATUS 0xBD
#define OP_READ_CD 0xBE

#define SENSE_NOT_READY 0x02
#define SENSE_MEDIUM_ERROR 0x03
#define SENSE_ILLEGAL_REQUEST 0x05
#define SENSE_UNIT_ATTENTION 0x06
#define SENSE_DATA_PROTECT 0x07

#define ASC_INVALID_COMMAND 0x20
#define ASC_LBA_OUT_OF_RANGE 0x21
#define ASC_INVALID_FIELD 0x24
#define ASC_ILLEGAL_TRACK_MODE 0x64
#define ASC_WRITE_PROTECTED 0x27
#define ASC_MEDIUM_CHANGED 0x28
#define ASC_MEDIUM_NOT_PRESENT 0x3A
#define ASC_SAVING_PARAMS_NOT_SUPPORTED 0x39
#define ASC_MEDIUM_REMOVAL_PREVENTED 0x53

#define FEATURE_CORE 0x0001
#define FEATURE_MORPHING 0x0002
#define FEATURE_REMOVABLE 0x0003
#define FEATURE_WRITE_PROTECT 0x0004
#define FEATURE_RANDOM_READABLE 0x0010
#define FEATURE_MULTI_READ 0x001D
#define FEATURE_CD_READ 0x001E
#define FEATURE_INCREMENTAL_WRITE 0x0021
#define FEATURE_FORMATTABLE 0x0023
#define FEATURE_RESTRICTED_OVERWRITE 0x0026
#define FEATURE_CD_MASTERING 0x002E
#define FEATURE_TRACK_AT_ONCE 0x002D

#define PROFILE_CDROM 0x0008
#define PROFILE_CDRW 0x000A

#define CD_SPEED_KBPS 704u /* Single 4x CLV setting, in MMC kB/s. */
#define ATIP_SPECIAL_INFO_1 0xC1 /* Standard-speed CD-RW, 2x OPC reference. */
#define CD_ATIP_MAX_LBA (100u * 60u * 75u - 1u - 150u) /* 99:59:74 */
#define INQUIRY_VENDOR "PHONESTK" /* T10 vendor identification field is 8 bytes. */

/* MMC data block types for the three supported host data layouts. */
#define DB_MODE1 0x08u
#define DB_XA_FORM1 0x0Au
#define DB_XA_SUBHEADER 0x0Bu
#define DATA_BLOCK_TYPES ((1u << DB_MODE1) | (1u << DB_XA_FORM1) | (1u << DB_XA_SUBHEADER))

/* MMC page 05h. Packet size and audio pause are big-endian. */
static const uint8_t default_write_page[52] = {
    0x05, 0x32, 0x40, 0x05, 0x08, [13] = 32, [15] = 150,
};
static const uint8_t write_page_mask[52] = {
    0x05, 0x32, 0x63, 0xF7, 0x0B, 0xFF, [8] = 0x20,
    [10] = 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    [48] = 0xFF, 0xFF, 0xFF, 0xFF,
};

typedef struct {
    scsi_sense_t sense;
    bool sense_valid;
    bool ua_pending;
    scsi_sense_t ua_sense;
    bool prevent;
    bool event_pending;
    bool busy_reported;
    bool features_changed;
    bool write_page_selected;
    uint8_t event_code;
    uint16_t cue_sector_size; /* program data form for SAO */
    uint8_t write_page[sizeof(default_write_page)];
    char serial[24];
} scsi_state_t;

static scsi_state_t s_scsi;
static scsi_write_debug_t s_write_debug;

static bool begin_command(uint8_t opcode)
{
    /* REQUEST SENSE must return the sense data left by the previous command,
       so it is the one command that must not clear it first. */
    if (opcode == OP_REQUEST_SENSE) {
        return true;
    }
    s_scsi.sense_valid = false;
    memset(&s_scsi.sense, 0, sizeof(s_scsi.sense));
    /* Capability/identity queries must remain usable across a media change;
       some burning applications issue GET CONFIGURATION before REQUEST SENSE
       and otherwise display "Current Profile: N/A" forever. */
    bool ua_exempt = opcode == OP_INQUIRY ||
                     opcode == OP_GET_EVENT_STATUS ||
                     opcode == OP_GET_CONFIGURATION ||
                     opcode == OP_MODE_SENSE_6 ||
                     opcode == OP_MODE_SENSE_10;
    if (s_scsi.ua_pending && !ua_exempt) {
        s_scsi.sense = s_scsi.ua_sense;
        s_scsi.sense_valid = true;
        /* Report the unit attention once.  A compliant host follows with
           REQUEST SENSE; a simpler burning app at least recovers on retry. */
        s_scsi.ua_pending = false;
        return false;
    }
    /* Capability and event polling remain available during an immediate
       operation. Hold media I/O and tray changes until the sidecar is durable. */
    if (opcode != OP_INQUIRY && opcode != OP_GET_CONFIGURATION && opcode != OP_GET_EVENT_STATUS) {
        media_operation_t op = media_operation();
        if (op == MEDIA_FORMATTING || op == MEDIA_ERASING) {
            scsi_set_sense(SENSE_NOT_READY, 0x04, op == MEDIA_FORMATTING ? 0x04 : 0x07);
            return false;
        }
        /* Leave the discovery and setup commands for a repair format available. */
        if (op == MEDIA_FORMAT_ERROR && !ua_exempt && opcode != 0x04 && opcode != OP_BLANK &&
            opcode != OP_READ_FORMAT_CAPACITIES && opcode != OP_START_STOP_UNIT &&
            opcode != OP_MODE_SELECT_6 && opcode != OP_MODE_SELECT_10 && opcode != OP_PREVENT_ALLOW) {
            scsi_set_sense(SENSE_MEDIUM_ERROR, 0x31, 0x00); /* medium format corrupted */
            return false;
        }
    }
    return true;
}

static int32_t fail(uint8_t key, uint8_t asc, uint8_t ascq)
{
    s_scsi.sense.key = key;
    s_scsi.sense.asc = asc;
    s_scsi.sense.ascq = ascq;
    s_scsi.sense_valid = true;
    return -1;
}

static int32_t require_media(void)
{
    const media_status_t *m = media_get();
    if (!m->present) {
        return fail(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT, 0);
    }
    return 0;
}

static uint32_t nominal_capacity(const media_status_t *m)
{
    return m->nominal_lba ? m->nominal_lba : m->capacity_lba;
}

static bool uses_extended_capacity(const media_status_t *m)
{
    return nominal_capacity(m) > CD_ATIP_MAX_LBA;
}

static int32_t copy_response(uint8_t *out, uint32_t cap, const uint8_t *response,
                             uint32_t len, uint32_t alloc)
{
    if (len > alloc) len = alloc;
    if (len > cap) len = cap;
    if (len) memcpy(out, response, len);
    return (int32_t)len;
}

void scsi_init(void)
{
    memset(&s_scsi, 0, sizeof(s_scsi));
    memcpy(s_scsi.write_page, default_write_page, sizeof(default_write_page));
    util_safe_copy(s_scsi.serial, sizeof(s_scsi.serial), "PHONESTKCDRW0001");
}

void scsi_bot_reset(void)
{
    s_scsi.sense_valid = false;
    memset(&s_scsi.sense, 0, sizeof(s_scsi.sense));
}

void scsi_set_serial(const char *serial)
{
    if (serial) {
        util_safe_copy(s_scsi.serial, sizeof(s_scsi.serial), serial);
    }
}

const scsi_sense_t *scsi_get_sense(void)
{
    return &s_scsi.sense;
}

void scsi_set_sense(uint8_t key, uint8_t asc, uint8_t ascq)
{
    s_scsi.sense.key = key;
    s_scsi.sense.asc = asc;
    s_scsi.sense.ascq = ascq;
    s_scsi.sense_valid = true;
}

const scsi_write_debug_t *scsi_write_debug(void)
{
    return &s_write_debug;
}

bool scsi_ua_pending(void)
{
    return s_scsi.ua_pending;
}

bool scsi_media_locked(void)
{
    return s_scsi.prevent;
}

static void set_ua(uint8_t key, uint8_t asc, uint8_t ascq)
{
    s_scsi.ua_pending = true;
    s_scsi.ua_sense.key = key;
    s_scsi.ua_sense.asc = asc;
    s_scsi.ua_sense.ascq = ascq;
}

void scsi_notify_media_change(bool inserted)
{
    s_scsi.busy_reported = false;
    s_scsi.features_changed = false;
    s_scsi.write_page_selected = false;
    s_scsi.cue_sector_size = 0;
    memcpy(s_scsi.write_page, default_write_page, sizeof(default_write_page));
    set_ua(SENSE_UNIT_ATTENTION, ASC_MEDIUM_CHANGED, 0);
    scsi_notify_media_event(inserted ? 2 : 3);
}

void scsi_notify_media_event(uint8_t event_code)
{
    s_scsi.event_code = event_code;
    s_scsi.event_pending = true;
}

bool scsi_is_read_command(uint8_t opcode)
{
    return opcode == OP_READ_10 || opcode == OP_READ_12 || opcode == OP_READ_CD;
}

bool scsi_is_write_command(uint8_t opcode)
{
    return opcode == OP_WRITE_10 || opcode == OP_WRITE_12 ||
           opcode == 0x2E || opcode == 0xAE; /* WRITE AND VERIFY */
}

static uint32_t rd10_lba(const uint8_t *cdb)
{
    return util_be32(cdb + 2);
}

static uint32_t rd10_blocks(const uint8_t *cdb)
{
    return util_be16(cdb + 7);
}

/* One data track per session. Unrecorded areas have no sector header. */
static unsigned track_at_lba(const media_status_t *m, uint32_t lba)
{
    unsigned track = m->session_count;
    while (track && lba < m->session_starts[track - 1]) track--;
    return track;
}

bool scsi_read_params(const uint8_t cdb[SCSI_CDB_MAX], uint32_t *lba, uint32_t *blocks)
{
    if (!begin_command(cdb[0])) {
        return false;
    }
    if (cdb[0] != OP_READ_10 && cdb[0] != OP_READ_12 &&
        cdb[0] != OP_READ_CD) {
        fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0);
        return false;
    }
    if (require_media() < 0) {
        return false;
    }
    const media_status_t *m = media_get();
    uint32_t l = rd10_lba(cdb);
    uint32_t n;
    uint8_t expected = 0;
    if (cdb[0] == OP_READ_CD) {
        /* Support the common cooked-user-data form.  Main-channel selection
           bits for sync/header/ECC/subchannel are rejected rather than
           returning fabricated raw sectors. */
        expected = (cdb[1] >> 2) & 0x07;
        uint8_t select = cdb[9];
        if (expected > 5 || select != 0x10 /* user data only, including no C2 error pointers */ ||
            (cdb[10] & 0x07) != 0) {
            fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return false;
        }
        n = ((uint32_t)cdb[6] << 16) | ((uint32_t)cdb[7] << 8) | cdb[8];
    } else {
        n = cdb[0] == OP_READ_10 ? rd10_blocks(cdb) : util_be32(cdb + 6);
    }
    if (n == 0) {
        *lba = l;
        *blocks = 0;
        return true;
    }
    if (n > UINT32_MAX / SCSI_SECTOR_SIZE) {
        fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        return false;
    }
    if (m->kind == MEDIA_KIND_CDRW && m->blank && !m->formatted) {
        /* A blank sequential disc has no readable user track. */
        fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
        return false;
    }
    /* Classic CD lead-in/lead-out probes use virtual addresses outside the
       backing file. Extended images use the entire LBA range for real I/O. */
    if (l >= m->capacity_lba) {
        if (expected || uses_extended_capacity(m)) {
            fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
            return false;
        }
        LOGF("READ lead-in/out lba=%lu blocks=%lu -> zero",
             (unsigned long)l, (unsigned long)n);
        *lba = l;
        *blocks = n;
        return true;
    }
    if ((uint64_t)l + n > m->capacity_lba) {
        fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
        return false;
    }
    if (expected) {
        uint32_t end = l + n;
        unsigned track = track_at_lba(m, l);
        if (!track || (!m->formatted && end > m->data_lba)) {
            fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
            return false;
        }
        for (; track <= m->session_count && m->session_starts[track - 1] < end; ++track) {
            if (expected != (m->session_xa[track - 1] ? 4 : 2)) {
                fail(SENSE_ILLEGAL_REQUEST, ASC_ILLEGAL_TRACK_MODE, 0);
                return false;
            }
        }
    }
    *lba = l;
    *blocks = n;
    return true;
}

static media_sector_mode_t selected_mode(void)
{
    if (!s_scsi.write_page_selected) return MEDIA_MODE_AUTO;
    return s_scsi.write_page[8] == 0x20 ? MEDIA_XA_FORM1 : MEDIA_MODE1;
}

/* MODE SELECT negotiates cooked blocks. Existing burners may also supply
 * an intact data frame, whose header and XA subheader are checked on receipt. */
static bool write_size_supported(uint32_t size)
{
    uint8_t type = s_scsi.write_page[4];
    if (s_scsi.cue_sector_size) return size == s_scsi.cue_sector_size;
    if (type == 0 || (s_scsi.write_page[3] & 0x0F) == 0) return false; /* SAO needs its cue */
    if (type == DB_XA_SUBHEADER) return size == 2056;
    if (size == 2048 || size == 2352 || size == 2368 || size == 2448) return true;
    if (size == 2056) return !s_scsi.write_page_selected;
    return (size == 2336 || size == 2332) && selected_mode() != MEDIA_MODE1;
}

bool scsi_write_data(uint32_t lba, const void *data, uint32_t blocks, uint32_t source_size)
{
    media_write_result_t result = media_write_sectors(lba, data, blocks, source_size, selected_mode());
    if (result == MEDIA_WRITE_OK) return true;
    if (result == MEDIA_WRITE_BAD_FORMAT) fail(SENSE_ILLEGAL_REQUEST, ASC_ILLEGAL_TRACK_MODE, 0);
    else fail(SENSE_MEDIUM_ERROR, 0x0C, 0);
    return false;
}

bool scsi_write_params(const uint8_t cdb[SCSI_CDB_MAX], uint32_t data_len,
                       uint32_t *lba, uint32_t *blocks, uint32_t *source_block_size,
                       bool *discard)
{
    memset(&s_write_debug, 0, sizeof(s_write_debug));
    if (discard) *discard = false;
    if (!begin_command(cdb[0])) {
        return false;
    }
    if (!scsi_is_write_command(cdb[0])) {
        fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0);
        return false;
    }
    const media_status_t *m = media_get();
    if (!m->present) {
        fail(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT, 0);
        return false;
    }
    if (!m->writable || m->write_protected) {
        fail(SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
        return false;
    }
    uint32_t l = rd10_lba(cdb);
    bool is12 = (cdb[0] == OP_WRITE_12 || cdb[0] == 0xAE);
    uint32_t n = is12 ? util_be32(cdb + 6) : rd10_blocks(cdb);
    s_write_debug.lba = l;
    s_write_debug.blocks = n;
    if (n == 0) {
        if (data_len != 0) {
            fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            return false;
        }
        *lba = l;
        *blocks = 0;
        *source_block_size = SCSI_SECTOR_SIZE;
        return true;
    }
    if (data_len == 0 || data_len % n != 0) {
        fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        return false;
    }
    uint32_t block_size = data_len / n;
    s_write_debug.source_block_size = block_size;
    if (!write_size_supported(block_size)) {
        fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        return false;
    }
    uint64_t end = (uint64_t)l + n;
    if (end > m->capacity_lba) {
        /* Real CD-RW burners accept lead-in/lead-out writes that lie outside
           the user data area.  We cannot store them, but must consume the
           data and return GOOD so TAO/SAO sessions can proceed. */
        if (!m->formatted && !m->complete && !uses_extended_capacity(m) && l >= m->capacity_lba) {
            s_write_debug.discard = 1;
            if (discard) *discard = true;
            *lba = l;
            *blocks = n;
            *source_block_size = block_size;
            return true;
        }
        fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
        return false;
    }
    if (!media_can_write(l, n)) {
        fail(SENSE_ILLEGAL_REQUEST, 0x21, 0x02); /* invalid address for write */
        return false;
    }
    *lba = l;
    *blocks = n;
    *source_block_size = block_size;
    return true;
}

static void put_mode_page(uint8_t *buf, uint32_t *len, uint8_t page, uint8_t pc)
{
    const media_status_t *m = media_get();
    uint8_t *p = buf + *len;
    switch (page) {
    case 0x01: {
        p[0] = 0x01;
        p[1] = 0x0A;
        memset(p + 2, 0, 10);
        p[2] = 0x80; /* AWRE */
        p[3] = 0x20; /* read retry count */
        *len += 12;
        break;
    }
    case 0x05: {
        const uint8_t *values = s_scsi.write_page;
        if (pc == 1) values = write_page_mask;
        if (pc == 2) values = default_write_page;
        memcpy(p, values, sizeof(default_write_page));
        *len += sizeof(default_write_page);
        break;
    }
    case 0x30: {
        p[0] = 0x30;
        p[1] = 0x0E;
        memset(p + 2, 0, 0x0E);
        p[2] = 0x03; /* BUEFS | TWBFS */
        p[3] = 0x01; /* BUEFE enabled */
        *len += 16;
        break;
    }
    case 0x08: {
        p[0] = 0x08;
        p[1] = 0x0A;
        memset(p + 2, 0, 10);
        p[2] = 0x04; /* WCE */
        *len += 12;
        break;
    }
    case 0x0D: {
        p[0] = 0x0D;
        p[1] = 0x06;
        memset(p + 2, 0, 6);
        p[4] = 0;
        p[5] = 60;
        p[6] = 0;
        p[7] = 75;
        *len += 8;
        break;
    }
    case 0x2A: {
        p[0] = 0x2A;
        p[1] = 34; /* fixed fields and one 4-byte write speed descriptor */
        memset(p + 2, 0, p[1]);
        p[2] = 0x07; /* CD-R read, CD-RW read, Method 2 */
        p[3] = (m->present && m->writable && !m->write_protected) ? 0x02 : 0x00;
        p[4] = 0x50; /* multisession and Mode 2 Form 1 reads */
        p[6] = 0x29; /* tray, eject, lock */
        util_put_be16(p + 8, CD_SPEED_KBPS);  /* legacy maximum read speed */
        util_put_be16(p + 12, 2);             /* 2 KiB buffer */
        util_put_be16(p + 14, CD_SPEED_KBPS); /* legacy current read speed */
        util_put_be16(p + 18, CD_SPEED_KBPS); /* legacy maximum write speed */
        util_put_be16(p + 20, CD_SPEED_KBPS); /* legacy current write speed */
        util_put_be16(p + 28, CD_SPEED_KBPS); /* current write speed, CLV */
        util_put_be16(p + 30, 1);
        util_put_be16(p + 34, CD_SPEED_KBPS); /* descriptor: CLV, 4x */
        *len += 2 + p[1];
        break;
    }
    default:
        break;
    }
    if (pc == 1 && page != 0x05) memset(p + 2, 0, p[1]);
}

static int32_t mode_sense(const uint8_t *cdb, uint8_t *out, uint32_t cap, bool ten)
{
    const media_status_t *m = media_get();
    uint8_t page = cdb[2] & 0x3F;
    uint8_t pc = (cdb[2] >> 6) & 0x03;
    if (pc == 3) {
        return fail(SENSE_ILLEGAL_REQUEST, ASC_SAVING_PARAMS_NOT_SUPPORTED, 0);
    }
    uint8_t buf[160] = {0}; /* header and all supported pages */
    uint32_t header = ten ? 8 : 4;
    uint32_t len = header;
    bool wp = !m->present || !m->writable || m->write_protected;
    if (ten) {
        buf[3] = wp ? 0x80 : 0x00;
    } else {
        buf[2] = wp ? 0x80 : 0x00;
    }

    if (page == 0x3F) {
        static const uint8_t pages[] = {0x01, 0x05, 0x08, 0x0D, 0x2A, 0x30};
        for (size_t i = 0; i < sizeof(pages); i++) {
            put_mode_page(buf, &len, pages[i], pc);
        }
    } else {
        if (page != 0x01 && page != 0x05 && page != 0x08 &&
            page != 0x0D && page != 0x2A && page != 0x30) {
            return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        }
        put_mode_page(buf, &len, page, pc);
    }

    if (ten) {
        buf[0] = (uint8_t)((len - 2) >> 8);
        buf[1] = (uint8_t)(len - 2);
    } else {
        buf[0] = (uint8_t)(len - 1);
    }
    uint32_t alloc = ten ? util_be16(cdb + 7) : cdb[4];
    return copy_response(out, cap, buf, len, alloc);
}

static int32_t inquiry(const uint8_t *cdb, uint8_t *out, uint32_t cap)
{
    bool evpd = (cdb[1] & 1) != 0;
    uint8_t page = cdb[2];
    uint32_t alloc = util_be16(cdb + 3);
    if (!evpd) {
        if (page != 0) {
            return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        }
        uint8_t response[36] = {0x05, 0x80, 0x05, 0x02, 31}; /* Removable CD-ROM, SPC-3 */
        memcpy(response + 8, INQUIRY_VENDOR, 8);
        memcpy(response + 16, "CD-RW USB       ", 16);
        memcpy(response + 32, "1.00", 4);
        return copy_response(out, cap, response, sizeof(response), alloc);
    }

    if (page == 0x00) {
        const uint8_t response[] = {0x05, 0x00, 0x00, 3, 0x00, 0x80, 0x83};
        return copy_response(out, cap, response, sizeof(response), alloc);
    }
    uint32_t serial_len = (uint32_t)strlen(s_scsi.serial);
    if (page == 0x80) {
        uint8_t response[4 + sizeof(s_scsi.serial)] = {0x05, 0x80, 0, (uint8_t)serial_len};
        memcpy(response + 4, s_scsi.serial, serial_len);
        return copy_response(out, cap, response, 4 + serial_len, alloc);
    }
    if (page == 0x83) {
        /* One ASCII T10 vendor designator: vendor ID followed by the serial. */
        uint8_t response[16 + sizeof(s_scsi.serial)] = {
            0x05, 0x83, 0, (uint8_t)(12 + serial_len), 0x02, 0x01, 0, (uint8_t)(8 + serial_len),
        };
        memcpy(response + 8, INQUIRY_VENDOR, 8);
        memcpy(response + 16, s_scsi.serial, serial_len);
        return copy_response(out, cap, response, 16 + serial_len, alloc);
    }
    return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
}

static uint32_t current_profile(void)
{
    const media_status_t *m = media_get();
    if (!m->present) return 0;
    return m->kind == MEDIA_KIND_ISO ? PROFILE_CDROM : PROFILE_CDRW;
}

static void feature_begin(uint8_t *buf, uint32_t *len, uint16_t code,
                          uint8_t version, bool persistent, bool current,
                          uint8_t add_len)
{
    uint8_t *p = buf + *len;
    p[0] = (uint8_t)(code >> 8);
    p[1] = (uint8_t)code;
    p[2] = (uint8_t)((version << 2) | (persistent ? 2 : 0) | (current ? 1 : 0));
    p[3] = add_len;
    *len += 4 + add_len;
}

/* Each sequential Mastered session contains one data track. The
   invisible track in the next empty session is reported before it is written. */
static bool has_next_track(const media_status_t *m)
{
    return m->kind == MEDIA_KIND_CDRW && !m->formatted && !m->complete &&
           !m->session_open && m->session_count < MEDIA_MAX_SESSIONS &&
           m->nwa < m->capacity_lba;
}

static int32_t get_configuration(const uint8_t *cdb, uint8_t *buf, uint32_t cap)
{
    uint8_t request_type = cdb[1] & 3;
    if (request_type == 3) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    const media_status_t *m = media_get();
    bool has_media = m->present;
    bool cdrw = has_media && m->kind == MEDIA_KIND_CDRW;
    bool writable = cdrw && m->writable && !m->write_protected;
    bool packet = writable && m->formatted;
    bool sequential = writable && !m->formatted && !m->complete &&
                      (has_next_track(m) || m->session_open);
    uint16_t start_feature = util_be16(cdb + 2);
    uint8_t body[400];
    uint32_t len = 0;
    memset(body, 0, sizeof(body));

    /* RT=0 returns supported features, RT=1 only current ones, and RT=2
       exactly the requested feature, even when it is not current. */
#define WANT(feature, current) \
    ((request_type == 2 ? (feature) == start_feature : (feature) >= start_feature) && \
     (request_type != 1 || (current)))
    if (WANT(0x0000, true)) {
        bool cur_cdrom = current_profile() == PROFILE_CDROM;
        bool cur_cdrw = current_profile() == PROFILE_CDRW;
        feature_begin(body, &len, 0x0000, 0, true, true, 8);
        uint8_t *p = body + len - 8;
        util_put_be16(p + 0, PROFILE_CDRW);
        p[2] = cur_cdrw ? 1 : 0;
        util_put_be16(p + 4, PROFILE_CDROM);
        p[6] = cur_cdrom ? 1 : 0;
    }
    if (WANT(FEATURE_CORE, true)) {
        feature_begin(body, &len, FEATURE_CORE, 0, true, true, 4);
        uint8_t *p = body + len - 4;
        util_put_be32(p, 1); /* SCSI family physical interface */
    }
    if (WANT(FEATURE_MORPHING, true)) {
        feature_begin(body, &len, FEATURE_MORPHING, 1, true, true, 4);
    }
    if (WANT(FEATURE_REMOVABLE, true)) {
        feature_begin(body, &len, FEATURE_REMOVABLE, 0, true, true, 4);
        body[len - 4] = 0x29; /* tray, eject, lock, prevent jumper present */
    }
    if (WANT(FEATURE_WRITE_PROTECT, has_media && (!m->writable || m->write_protected))) {
        feature_begin(body, &len, FEATURE_WRITE_PROTECT, 0, false,
                      has_media && (!m->writable || m->write_protected), 4);
    }
    if (WANT(FEATURE_RANDOM_READABLE, has_media)) {
        feature_begin(body, &len, FEATURE_RANDOM_READABLE, 0, false, has_media, 8);
        uint8_t *p = body + len - 8;
        util_put_be32(p, SCSI_SECTOR_SIZE);
        util_put_be16(p + 4, packet ? 32 : 1);
        p[6] = 0x01; /* PP: Read/Write Error Recovery page is present */
    }
    if (WANT(FEATURE_MULTI_READ, has_media)) {
        feature_begin(body, &len, FEATURE_MULTI_READ, 0, false, has_media, 0);
    }
    if (WANT(FEATURE_CD_READ, has_media)) {
        feature_begin(body, &len, FEATURE_CD_READ, 1, false, has_media, 4);
    }
    if (WANT(FEATURE_INCREMENTAL_WRITE, sequential)) {
        feature_begin(body, &len, FEATURE_INCREMENTAL_WRITE, 1, false, sequential, 8);
        uint8_t *p = body + len - 8;
        util_put_be16(p, DATA_BLOCK_TYPES);
        p[2] = 0x01;              /* BUF */
        p[3] = 1;                 /* one link size */
        p[4] = 7;
    }
    if (WANT(FEATURE_FORMATTABLE, writable)) {
        feature_begin(body, &len, FEATURE_FORMATTABLE, 1, false, writable, 8);
    }
    if (WANT(FEATURE_RESTRICTED_OVERWRITE, packet)) {
        feature_begin(body, &len, FEATURE_RESTRICTED_OVERWRITE, 0, false, packet, 0);
    }
    if (WANT(FEATURE_TRACK_AT_ONCE, sequential)) {
        feature_begin(body, &len, FEATURE_TRACK_AT_ONCE, 2, false, sequential, 4);
        uint8_t *p = body + len - 4;
        p[0] = 0x42; /* BUF + CD-RW */
        util_put_be16(p + 2, DATA_BLOCK_TYPES);
    }
    if (WANT(FEATURE_CD_MASTERING, sequential)) {
        feature_begin(body, &len, FEATURE_CD_MASTERING, 0, false, sequential, 4);
        uint8_t *p = body + len - 4;
        p[0] = 0x22; /* Session-at-once, CD-RW */
        p[1] = 0x00;
        util_put_be16(p + 2, SCSI_MAX_CUE_SHEET);
    }
#undef WANT

    uint8_t header[8] = {0};
    util_put_be32(header, len + 4);
    util_put_be16(header + 6, current_profile());
    uint32_t n = util_be16(cdb + 7);
    if (n > cap) n = cap;
    if (n > sizeof(header) + len) n = sizeof(header) + len;
    if (n) memcpy(buf, header, n < sizeof(header) ? n : sizeof(header));
    if (n > sizeof(header)) memcpy(buf + sizeof(header), body, n - sizeof(header));
    return (int32_t)n;
}

static void atip_leadout(uint32_t lba, uint8_t out[3])
{
    if (lba > CD_ATIP_MAX_LBA) lba = CD_ATIP_MAX_LBA;
    util_format_lba_msf(lba, out);
}

static int32_t read_disc_information(uint8_t *buf)
{
    const media_status_t *m = media_get();
    if (require_media() < 0) return -1;
    memset(buf, 0, 36);
    util_put_be16(buf, 32);
    bool really_blank = m->blank && m->data_lba == 0;
    uint8_t erasable = (m->writable && !m->write_protected) ? 0x10 : 0;
    bool next = has_next_track(m);
    bool closed = !really_blank && !m->session_open && !next;
    /* A closed appendable session leaves an empty next session. Complete
       last session + incomplete disc (1Dh) is an invalid MMC combination. */
    uint8_t state = closed ? 3 : (m->session_open ? 1 : 0);
    uint8_t status = really_blank ? 0 : (closed ? 2 : 1);
    uint8_t last = m->session_count + (next ? 1 : 0);
    if (!last) last = 1;
    buf[2] = erasable | (uint8_t)(state << 2) | status;
    buf[3] = 1;
    buf[4] = last;
    buf[5] = last;
    buf[6] = last;
    buf[7] = m->complete ? 0x80 : 0x00;
    buf[8] = really_blank ? 0xFF : (m->session_xa[0] ? 0x20 : 0x00);
    if (m->complete) {
        util_put_be32(buf + 12, 0x00029900);
        util_put_be32(buf + 16, 0xFFFFFFFFu);
        util_put_be32(buf + 20, 0xFFFFFFFFu);
    } else if (really_blank) {
        util_put_be32(buf + 16, 0x00612217);
        if (nominal_capacity(m) == media_default_capacity_lba()) {
            buf[21] = 79;
            buf[22] = 59;
            buf[23] = 74;
        } else {
            atip_leadout(nominal_capacity(m), buf + 21);
        }
    } else if (!closed) {
        /* Virtual session boundaries have no stored lead-in/out sectors. */
        util_format_lba_msf(next ? m->nwa : m->track_start, buf + 17);
        util_format_lba_msf(m->capacity_lba, buf + 21);
    } else {
        util_put_be32(buf + 16, 0xFFFFFFFFu);
        util_put_be32(buf + 20, 0xFFFFFFFFu);
    }
    LOGF("DISCINFO blank=%d complete=%d data=%lu sessions=%u state=%u status=%u",
         m->blank ? 1 : 0, m->complete ? 1 : 0, (unsigned long)m->data_lba,
         buf[4], state, status);
    return really_blank ? 36 : 34;
}

static int32_t read_track_information(const uint8_t *cdb, uint8_t *buf)
{
    const media_status_t *m = media_get();
    if (require_media() < 0) return -1;
    uint8_t type = cdb[1] & 0x03;
    uint32_t number = util_be32(cdb + 2);
    bool next = has_next_track(m);
    uint8_t last = m->session_count + (next ? 1 : 0);
    uint32_t track = number;
    if (type == 0) { /* LBA */
        if (number >= m->capacity_lba) return fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
        if (next && number >= m->nwa) {
            track = last;
        } else {
            track = track_at_lba(m, number);
            if (!m->formatted && !m->session_open && number >= m->data_lba)
                return fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
        }
    } else if (type == 1) { /* track number */
        if (number == 0xFF) {
            if (!next && !m->session_open && !m->formatted)
                return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            track = last;
        } else if (number == 0) {
            track = 1; /* existing first-track alias */
        }
    } else if (type != 2) { /* session N starts at track N */
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    }
    if (!track || track > last) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);

    bool invisible = next && track == last;
    uint32_t start = invisible ? m->nwa : m->session_starts[track - 1];
    uint32_t end = track < m->session_count ? m->session_starts[track] : m->data_lba;
    uint32_t len = invisible ? 48 : 36;
    memset(buf, 0, len);
    util_put_be16(buf, len - 2);
    buf[2] = buf[3] = (uint8_t)track;
    util_put_be32(buf + 8, start);
    if (m->formatted) {
        buf[5] = 5;
        buf[6] = 0xB1;
        buf[7] = 2;
        util_put_be32(buf + 12, UINT32_MAX);
        util_put_be32(buf + 20, 32);
        util_put_be32(buf + 24, m->capacity_lba);
        util_put_be32(buf + 28, m->capacity_lba - 1);
    } else {
        bool active = m->session_open && track == m->session_count;
        bool writable = (invisible || active) && m->writable && !m->write_protected;
        buf[5] = invisible ? 5 : 4;
        buf[6] = invisible ? 0x4F : (m->session_xa[track - 1] ? 2 : 1);
        if (!invisible && end > start) {
            buf[7] = 2; /* LRA valid */
            util_put_be32(buf + 28, end - 1);
        }
        if (writable) {
            buf[7] |= 1; /* NWA valid only for the recording target */
            util_put_be32(buf + 12, m->nwa);
            util_put_be32(buf + 16, m->capacity_lba - m->nwa);
        }
        util_put_be32(buf + 24, (invisible || active ? m->capacity_lba : end) - start);
    }
    return (int32_t)len;
}

static void toc_address(uint8_t *buf, bool msf, uint32_t lba)
{
    if (msf) {
        buf[0] = 0;
        util_format_lba_msf(lba, buf + 1);
    } else {
        util_put_be32(buf, lba);
    }
}

typedef struct {
    uint8_t *buf;
    uint32_t limit;
    uint32_t len;
} toc_reply_t;

/* A header-only probe still needs the length of the entire layout. */
static void toc_append(toc_reply_t *reply, const uint8_t *entry, uint32_t size)
{
    if (reply->len < reply->limit) {
        uint32_t room = reply->limit - reply->len;
        memcpy(reply->buf + reply->len, entry, room < size ? room : size);
    }
    reply->len += size;
}

static void toc_track(toc_reply_t *reply, uint8_t ctrl, uint8_t track, bool msf, uint32_t lba)
{
    uint8_t entry[8] = {0, ctrl, track};
    toc_address(entry + 4, msf, lba);
    toc_append(reply, entry, sizeof(entry));
}

static void full_toc_session(toc_reply_t *reply, const media_status_t *m, uint8_t session,
                             uint8_t ctrl, uint32_t leadout, bool more)
{
    uint8_t entry[11] = {session, ctrl, 0, 0xA0};
    entry[8] = session; /* one recorded data track in each session */
    entry[9] = m->session_xa[session - 1] ? 0x20 : 0;
    toc_append(reply, entry, sizeof(entry));
    entry[3] = 0xA1;
    entry[9] = 0;
    toc_append(reply, entry, sizeof(entry));
    entry[3] = 0xA2;
    util_format_lba_msf(leadout, entry + 8);
    toc_append(reply, entry, sizeof(entry));
    entry[3] = session; /* lead-in TNO is zero, POINT carries the track */
    util_format_lba_msf(m->session_starts[session - 1], entry + 8);
    toc_append(reply, entry, sizeof(entry));
    if (more) {
        entry[1] = 0x54; /* mode-5 Q, data track */
        entry[3] = 0xB0;
        util_format_lba_msf(leadout, entry + 4); /* next program area */
        entry[7] = session == 1 ? 2 : 1;
        util_format_lba_msf(m->capacity_lba, entry + 8);
        toc_append(reply, entry, sizeof(entry));
        if (session == 1) {
            /* C0 exists only in the first multisession lead-in. */
            const uint8_t c0[11] = {1, 0x54, 0, 0xC0, ATIP_SPECIAL_INFO_1, 0x40, 0xC4, 0, 97, 26, 50};
            toc_append(reply, c0, sizeof(c0));
        }
    }
}

/* Sequential images have no stored gap between the last lead-out and the next track. */
static uint32_t last_closed_leadout(const media_status_t *m)
{
    if (!m->session_open) return m->data_lba;
    return m->session_count > 1 ? m->session_starts[m->session_count - 1] : 0;
}

static int32_t read_toc(const uint8_t *cdb, uint8_t *buf, uint32_t cap)
{
    const media_status_t *m = media_get();
    if (require_media() < 0) return -1;
    bool msf = (cdb[1] & 0x02) != 0;
    uint8_t format = cdb[2] & 0x0F;
    uint8_t start = cdb[6];
    if ((cdb[1] & ~0x02) != 0) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    uint32_t alloc = util_be16(cdb + 7);
    toc_reply_t reply = {buf, cap < alloc ? cap : alloc, 4};
    uint8_t header[4] = {0};
    if (format <= 2) {
        uint8_t closed = m->session_count;
        if (m->session_open && closed) closed--;
        if (!closed || !m->data_lba) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        header[2] = 1;
        header[3] = closed;
        uint8_t ctrl = m->formatted ? 0x15 : 0x14;
        uint32_t leadout = last_closed_leadout(m);
        if (m->formatted) {
            leadout = uses_extended_capacity(m) ? m->capacity_lba : nominal_capacity(m);
            if (leadout == 358400) leadout = format == 0 ? 359336 : 359848;
        }
        if (!start) start = 1;
        if (format == 0) {
            if (start > closed && start != 0xAA) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            for (uint8_t i = start; i <= closed; i++) {
                toc_track(&reply, ctrl, i, msf, m->session_starts[i - 1]);
            }
            toc_track(&reply, ctrl, 0xAA, msf, leadout);
        } else if (format == 1) {
            toc_track(&reply, ctrl, closed, msf, m->session_starts[closed - 1]);
        } else {
            if (start > closed) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
            for (uint8_t i = start; i <= closed; i++) {
                bool more = i < m->session_count || has_next_track(m);
                uint32_t end = i < closed ? m->session_starts[i] : leadout;
                full_toc_session(&reply, m, i, ctrl, end, more);
            }
        }
    } else if (format == 4 && m->kind == MEDIA_KIND_CDRW) {
        /* Orange Book III vol. 1: standard-speed media span 1x to 4x.
           A1 has L=000, H=0010. The drive selects only 4x on this medium. */
        uint8_t atip[28] = {ATIP_SPECIAL_INFO_1, 0x40, 0xC4, 0, 97, 26, 50,
                            [12] = 0x02, [14] = 0x80};
        atip_leadout(nominal_capacity(m), atip + 8);
        toc_append(&reply, atip, sizeof(atip));
    } else if (format != 3) {
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    }
    util_put_be16(header, reply.len - 2);
    if (reply.limit) memcpy(buf, header, reply.limit < 4 ? reply.limit : 4);
    return (int32_t)(reply.len < reply.limit ? reply.len : reply.limit);
}

static int32_t get_event_status(const uint8_t *cdb, uint8_t *out, uint32_t cap)
{
    bool polled = (cdb[1] & 0x01) != 0;
    uint8_t classes = cdb[4];
    uint16_t alloc = util_be16(cdb + 7);
    if (!polled) {
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    }
    uint8_t buf[8] = {0};
    bool delivered = alloc >= sizeof(buf) && cap >= sizeof(buf);
    buf[3] = 0x5E;
    media_operation_t op = media_operation();
    bool busy = op == MEDIA_FORMATTING || op == MEDIA_ERASING;
    if (!busy) s_scsi.busy_reported = false;
    uint32_t len = 8;
    if ((classes & 0x02) && s_scsi.features_changed && op == MEDIA_IDLE) {
        /* Operational Change: the sequential/packet write features changed.
           cdrom.sys uses this event to re-query current MMC capabilities. */
        buf[2] = 1;
        buf[4] = 2; /* Change Occurred */
        util_put_be16(buf + 6, 1); /* Feature Change */
        if (delivered) s_scsi.features_changed = false;
    } else if ((classes & 0x10) && (s_scsi.event_pending || !(classes & 0x40))) {
        buf[2] = 4; /* Media class */
        buf[4] = s_scsi.event_pending ? s_scsi.event_code : 0;
        buf[5] = media_is_present() ? 0x02 : 0x01; /* present / tray open */
        if (delivered) s_scsi.event_pending = false;
    } else if (classes & 0x40) {
        buf[2] = 6; /* Device Busy class */
        if (busy) {
            /* Windows immediately polls again after every nonzero event. */
            buf[4] = s_scsi.busy_reported ? 0 : 1;
            buf[5] = 2; /* Immediate operation in progress */
            if (delivered) s_scsi.busy_reported = true;
        }
    } else if (classes & 0x0E) {
        /* No change in operational, power or external-request classes. */
        buf[2] = (classes & 0x02) ? 1 : ((classes & 0x04) ? 2 : 3);
        if (buf[2] == 2) buf[5] = 1; /* active */
    } else {
        buf[2] = 0x80;
        len = 4;
    }
    util_put_be16(buf, len - 2);
    return copy_response(out, cap, buf, len, alloc);
}

static uint32_t read_capacity_blocks(const media_status_t *m)
{
    /* A recorded sequential CD has a readable extent and a separate writable
       capacity. Retain nominal capacity for the blank-disc Explorer dialog. */
    return !m->formatted && m->data_lba ? m->data_lba : m->capacity_lba;
}

static int32_t read_capacity(uint8_t *buf)
{
    if (require_media() < 0) return -1;
    memset(buf, 0, 8);
    uint32_t blocks = read_capacity_blocks(media_get());
    util_put_be32(buf, blocks ? blocks - 1 : 0);
    util_put_be32(buf + 4, SCSI_SECTOR_SIZE);
    return 8;
}

static int32_t get_performance(const uint8_t *cdb, uint8_t *buf, uint32_t cap)
{
    const media_status_t *m = media_get();
    uint32_t blocks = m->present ? read_capacity_blocks(m) : media_default_capacity_lba();
    uint8_t response[24] = {0};
    uint32_t len = 8;
    if (cdb[10] == 0) {
        bool write = (cdb[1] & 4) != 0;
        uint8_t except = cdb[1] & 3;
        if ((cdb[1] & 0xF8) != 0x10 || except == 3)
            return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        response[4] = (write ? 2 : 0) | (except ? 1 : 0);
        if (write && m->present)
            blocks = m->writable && !m->write_protected ? m->capacity_lba : 0;
        /* The nominal extent starts at zero. Starting LBA only filters
           exception locations (Except=01b), and this CLV model has none. */
        if (!except && blocks) {
            util_put_be32(response + 12, CD_SPEED_KBPS);
            util_put_be32(response + 16, blocks - 1);
            util_put_be32(response + 20, CD_SPEED_KBPS);
            len = sizeof(response);
        }
    } else if (cdb[10] == 3 && cdb[1] == 0) {
        /* Report the drive maximum even without recordable media. End LBA
           matches READ CAPACITY for mounted media (MMC-5 6.8.3.5). */
        if (blocks) {
            util_put_be32(response + 12, blocks - 1);
            util_put_be32(response + 16, CD_SPEED_KBPS);
            util_put_be32(response + 20, CD_SPEED_KBPS);
            len = sizeof(response);
        }
    } else {
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    }
    util_put_be32(response, len - 4); /* full length even on a header-only probe */
    if (!util_be16(cdb + 8)) len = 8;
    if (len > cap) len = cap;
    if (len) memcpy(buf, response, len);
    return (int32_t)len;
}

static uint32_t full_format_limit(const media_status_t *m)
{
    uint32_t blocks = nominal_capacity(m);
    /* Preserve the classic CD-RW packet overhead. Extended images store
       only user sectors, with the MMC type 10h count aligned to 32 sectors. */
    if (!uses_extended_capacity(m) && blocks > 295264u) blocks = 295264u;
    return blocks - blocks % 32u;
}

static void put_capacity_descriptor(uint8_t *d, uint32_t blocks, uint8_t code, uint32_t parameter)
{
    util_put_be32(d, blocks);
    d[4] = code;
    util_put_be24(d + 5, parameter);
}

static int32_t read_format_capacities(uint8_t *buf)
{
    const media_status_t *m = media_get();
    uint32_t physical = nominal_capacity(m);
    bool cdrw = m->present && m->kind == MEDIA_KIND_CDRW;
    bool sequential = cdrw && !m->formatted;
    uint32_t blocks = sequential ? last_closed_leadout(m) : m->capacity_lba;
    uint8_t type = 2;
    if (sequential && m->blank) {
        /* Explorer recognizes a blank 700 MiB disc at its nominal capacity. */
        type = 1;
        blocks = physical;
    } else if (!m->present || (sequential && !blocks)) {
        /* MMC-5 table 462 also uses type 3 until the first session is closed. */
        type = 3;
        blocks = media_default_capacity_lba();
    }
    put_capacity_descriptor(buf + 4, blocks, type, SCSI_SECTOR_SIZE);
    uint32_t packet_limit = full_format_limit(m);
    if (!cdrw || !m->writable || m->write_protected || !packet_limit) {
        util_put_be32(buf, 8);
        return 12;
    }
    util_put_be32(buf, 24);
    /* MMC-5 6.24.3.3 requires 00h before 10h to report whole-disc sequential capacity. */
    put_capacity_descriptor(buf + 12, physical, 0x00, SCSI_SECTOR_SIZE);
    put_capacity_descriptor(buf + 20, packet_limit, 0x10 << 2, 32);
    return 28;
}

static int32_t request_sense(const uint8_t *cdb, uint8_t *buf, uint32_t cap)
{
    uint8_t response[18] = {0x70, [7] = 10};
    media_operation_t op = media_operation();
    scsi_sense_t sense = s_scsi.sense_valid ? s_scsi.sense : (scsi_sense_t){0};
    bool prior_busy = sense.key == SENSE_NOT_READY && sense.asc == 0x04;
    if (!s_scsi.sense_valid || prior_busy) {
        if (op == MEDIA_FORMATTING || op == MEDIA_ERASING) {
            sense = (scsi_sense_t){SENSE_NOT_READY, 0x04, op == MEDIA_FORMATTING ? 0x04 : 0x07};
            response[15] = 0x80; /* SKSV and progress, including direct REQUEST SENSE polling */
            util_put_be16(response + 16, media_operation_progress());
        } else if (op == MEDIA_FORMAT_ERROR) {
            sense = (scsi_sense_t){SENSE_MEDIUM_ERROR, 0x31, 0};
        }
    }
    response[2] = sense.key;
    response[12] = sense.asc;
    response[13] = sense.ascq;
    s_scsi.sense_valid = false;
    memset(&s_scsi.sense, 0, sizeof(s_scsi.sense));
    return copy_response(buf, cap, response, sizeof(response), cdb[4]);
}

/* IMMED acknowledges acceptance. Completion and the Feature Change event
   follow the last real FatFs sync. There is no simulated optical latency. */
void scsi_task(void)
{
    media_operation_t op = media_operation();
    if (op != MEDIA_FORMATTING && op != MEDIA_ERASING) return;
    media_step_operation();
    if (media_operation() == MEDIA_IDLE) s_scsi.features_changed = true;
}

static int32_t start_operation(media_operation_t op, uint32_t blocks, bool immediate)
{
    if (!media_start_operation(op, blocks)) return fail(SENSE_MEDIUM_ERROR, 0x0C, 0);
    s_scsi.busy_reported = false;
    s_scsi.features_changed = false;
    if (immediate) return 0;
    do {
        scsi_task();
    } while (media_operation() == op);
    return media_operation() == MEDIA_IDLE ? 0 : fail(SENSE_MEDIUM_ERROR, 0x0C, 0);
}

static int32_t format_unit(const uint8_t *cdb, const uint8_t *data, uint32_t len)
{
    if (require_media() < 0) return -1;
    const media_status_t *m = media_get();
    if (!m->writable || m->write_protected) {
        return fail(SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
    }
    uint32_t blocks = 0;
    if (cdb[1] & 0x10) { /* FmtData */
        if ((cdb[1] & 7) != 1) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        if (!data || len != 12 || util_be16(data + 2) != 8)
            return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
        /* Only accept the 10h descriptor. The advertised 00h capacity is informational. */
        if ((data[8] >> 2) != 0x10 || data[9] || data[10] || data[11] != 32)
            return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
        blocks = util_be32(data + 4);
        uint32_t limit = full_format_limit(m);
        if (blocks == UINT32_MAX) blocks = limit;
        if (blocks == 0 || blocks > limit)
            return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
        blocks = (blocks + 31u) & ~31u;
    } else if (len != 0) {
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    }
    bool immediate = len && (data[1] & 0x02);
    LOGF("SCSI: FORMAT UNIT blocks=%lu immediate=%d", (unsigned long)blocks, immediate);
    return start_operation(MEDIA_FORMATTING, blocks, immediate);
}

static bool matches_streaming_rate(const uint8_t *rate)
{
    uint32_t kilobytes = util_be32(rate);
    uint32_t milliseconds = util_be32(rate + 4);
    return (uint64_t)kilobytes * 1000 == (uint64_t)CD_SPEED_KBPS * milliseconds;
}

static int32_t set_streaming(const uint8_t *cdb, const uint8_t *data, uint32_t len)
{
    if (cdb[8]) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    if (len != util_be16(cdb + 9) || (len && (!data || len != 28)))
        return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
    if (!len || (data[0] & 4)) return 0; /* restore drive defaults */
    if ((data[0] & 0x18) || util_be32(data + 4) > util_be32(data + 8))
        return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
    if ((data[0] & 2) && (!matches_streaming_rate(data + 12) || !matches_streaming_rate(data + 20)))
        return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
    return 0; /* With Exact clear, the one CLV setting is the closest match. */
}

static int32_t start_stop(const uint8_t *cdb)
{
    uint8_t power = cdb[4] & 0xF0;
    if (power) {
        return 0; /* power condition is a no-op */
    }
    bool start = (cdb[4] & 0x01) != 0;
    bool loej = (cdb[4] & 0x02) != 0;
    if (!loej) {
        return 0; /* spin up/down is a no-op */
    }

    /* Virtual tray with real media state changes.  ImgBurn cycles the tray
       before verification so the host re-reads the TOC after finalization;
       a no-op here leaves its pre-burn layout cache in place. */
    if (!start) {
        if (s_scsi.prevent) {
            return fail(SENSE_ILLEGAL_REQUEST, ASC_MEDIUM_REMOVAL_PREVENTED, 0);
        }
        if (media_is_present()) {
            if (!media_eject()) return fail(SENSE_MEDIUM_ERROR, 0x0C, 0x00);
            scsi_notify_media_change(false);
        }
        return 0;
    }

    if (!media_is_present()) {
        if (!media_reload()) {
            return fail(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT, 0);
        }
        scsi_notify_media_change(true);
    }
    return 0;
}

static int32_t blank_command(const uint8_t *cdb)
{
    if (require_media() < 0) return -1;
    const media_status_t *m = media_get();
    if (!m->writable || m->write_protected) {
        return fail(SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
    }
    uint8_t type = cdb[1] & 0x07;
    if (type != 0 && type != 1 && type != 4) {
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    }
    return start_operation(MEDIA_ERASING, 0, (cdb[1] & 0x10) != 0);
}

static int32_t close_track_session(const uint8_t *cdb)
{
    if (require_media() < 0) return -1;
    const media_status_t *m = media_get();
    if (!m->writable || m->write_protected) return fail(SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
    uint8_t function = cdb[2] & 0x07;
    if (function == 0) {
        return 0;
    }
    if (function == 1) {
        if (!media_sync()) return fail(SENSE_MEDIUM_ERROR, 0x0C, 0);
        return 0;
    }
    if (function == 2 || function == 3) {
        /* With TAO/SAO the selected Multi-session bits determine whether
           closing the session leaves another invisible track. Preserve the
           appendable default for callers that never select a write page. */
        uint8_t write_type = s_scsi.write_page[2] & 0x0F;
        uint8_t multisession = s_scsi.write_page[3] >> 6;
        bool close_selected = s_scsi.write_page_selected && (write_type == 1 || write_type == 2);
        bool has_recording = m->session_open && m->data_lba > m->track_start;
        bool finalize = function == 3 || (has_recording && close_selected && multisession < 2);
        if (!media_close_session(finalize)) return fail(SENSE_MEDIUM_ERROR, 0x0C, 0);
        s_scsi.cue_sector_size = 0;
        if (finalize) s_scsi.features_changed = true;
        return 0;
    }
    return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
}

int32_t scsi_in_command(const uint8_t cdb[SCSI_CDB_MAX], uint8_t *buf, uint32_t cap)
{
    if (!begin_command(cdb[0])) {
        return -1;
    }
    if (!buf) cap = 0;
    switch (cdb[0]) {
    case 0xA4: { /* REPORT KEY */
        static const uint8_t rk[8] = {0x00, 0x06, 0x00, 0x00,
                                      0x25, 0xff, 0x01, 0x00};
        return copy_response(buf, cap, rk, sizeof(rk), util_be16(cdb + 8));
    }
    case OP_TEST_UNIT_READY:
        if (require_media() < 0) return -1;
        return 0;
    case OP_REQUEST_SENSE:
        return request_sense(cdb, buf, cap);
    case OP_INQUIRY:
        return inquiry(cdb, buf, cap);
    case OP_MODE_SENSE_6:
        return mode_sense(cdb, buf, cap, false);
    case OP_MODE_SENSE_10:
        return mode_sense(cdb, buf, cap, true);
    case OP_READ_CAPACITY_10: {
        uint8_t response[8];
        int32_t len = read_capacity(response);
        if (len < 0) return len;
        return copy_response(buf, cap, response, (uint32_t)len, sizeof(response));
    }
    case OP_READ_FORMAT_CAPACITIES:
    case OP_READ_DISC_INFORMATION:
    case OP_READ_TRACK_INFORMATION: {
        uint8_t response[48];
        int32_t len;
        if (cdb[0] == OP_READ_FORMAT_CAPACITIES) len = read_format_capacities(response);
        else if (cdb[0] == OP_READ_DISC_INFORMATION) len = read_disc_information(response);
        else len = read_track_information(cdb, response);
        if (len < 0) return len;
        return copy_response(buf, cap, response, (uint32_t)len, util_be16(cdb + 7));
    }
    case OP_READ_TOC:
        return read_toc(cdb, buf, cap);
    case OP_READ_HEADER: {
        if (require_media() < 0) return -1;
        uint32_t lba = util_be32(cdb + 2);
        const media_status_t *m = media_get();
        unsigned track = track_at_lba(m, lba);
        if (!track || lba >= (m->formatted ? m->capacity_lba : m->data_lba))
            return fail(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0);
        uint8_t header[8] = {m->session_xa[track - 1] ? 2 : 1};
        toc_address(header + 4, (cdb[1] & 2) != 0, lba);
        return copy_response(buf, cap, header, sizeof(header), util_be16(cdb + 7));
    }
    case OP_GET_CONFIGURATION:
        return get_configuration(cdb, buf, cap);
    case OP_GET_EVENT_STATUS:
        return get_event_status(cdb, buf, cap);
    case OP_MECHANISM_STATUS: {
        static const uint8_t response[8] = {[5] = 1}; /* one slot */
        return copy_response(buf, cap, response, sizeof(response), util_be16(cdb + 8));
    }
    case OP_MODE_SELECT_6:
    case OP_MODE_SELECT_10:
        if (cdb[0] == OP_MODE_SELECT_6 ? cdb[4] : util_be16(cdb + 7))
            return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
        return 0;
    case 0x04: /* FORMAT UNIT with no parameter list */
        return format_unit(cdb, NULL, 0);
    case OP_START_STOP_UNIT:
        return start_stop(cdb);
    case OP_PREVENT_ALLOW:
        s_scsi.prevent = (cdb[4] & 0x01) != 0;
        return 0;
    case OP_SYNCHRONIZE_CACHE_10:
        if (require_media() < 0) return -1;
        if (!media_sync()) {
            return fail(SENSE_MEDIUM_ERROR, 0x0C, 0x00);
        }
        return 0;
    case OP_BLANK:
        return blank_command(cdb);
    case OP_CLOSE_TRACK_SESSION:
        return close_track_session(cdb);
    case OP_RESERVE_TRACK: {
        if (require_media() < 0) return -1;
        const media_status_t *m = media_get();
        uint32_t reserved = util_be32(cdb + 5);
        if (!m->writable || m->write_protected) {
            return fail(SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
        }
        if ((!m->formatted && !has_next_track(m) && !m->session_open) ||
            (uint64_t)m->nwa + reserved > m->capacity_lba) {
            return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        }
        if (!media_reserve_track(m->nwa, reserved, selected_mode() == MEDIA_XA_FORM1)) {
            return fail(SENSE_MEDIUM_ERROR, 0x0C, 0x00);
        }
        return 0;
    }
    case OP_SEND_OPC:
        if (require_media() < 0) return -1;
        if (!media_get()->writable) {
            return fail(SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
        }
        return 0;
    case 0xA7: /* SET READ AHEAD */
        return 0;
    case OP_SET_STREAMING:
        return set_streaming(cdb, NULL, 0);
    case OP_SET_CD_SPEED:
        if (cdb[1]) return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
        return 0; /* All speed preferences select the single supported CLV rate. */
    case OP_READ_BUFFER_CAPACITY: {
        uint8_t response[12] = {0, 10};
        util_put_be32(response + 4, SCSI_SECTOR_SIZE);
        util_put_be32(response + 8, SCSI_SECTOR_SIZE);
        return copy_response(buf, cap, response, sizeof(response), util_be16(cdb + 7));
    }
    case OP_READ_BUFFER: {
        /* Legacy cdrecord probe. An empty buffer header disables burn-free. */
        static const uint8_t response[4] = {0};
        uint32_t alloc = ((uint32_t)cdb[6] << 16) | util_be16(cdb + 7);
        return copy_response(buf, cap, response, sizeof(response), alloc);
    }
    case OP_READ_DISC_STRUCTURE:
        if (require_media() < 0) return -1;
        /* No DVD/BD disc structures on either supported CD profile. */
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD, 0);
    case OP_GET_PERFORMANCE:
        return get_performance(cdb, buf, cap);
    case OP_READ_10:
    case OP_READ_12:
    case OP_READ_CD:
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0);
    case OP_WRITE_10:
    case OP_WRITE_12:
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0);
    case OP_VERIFY_10:
    case OP_VERIFY_12:
        if (require_media() < 0) return -1;
        return 0;
    default:
        return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0);
    }
}

static bool valid_write_page(const uint8_t *page)
{
    unsigned write_type = page[2] & 0x0F;
    unsigned track_mode = page[3] & 0x0F;
    unsigned block_type = page[4] & 0x0F;
    if (write_type > 2 || (page[2] & 0x10) || (page[3] >> 6) == 2 ||
        (page[8] != 0 && page[8] != 0x20))
        return false;
    /* cdrecord/wodim set track mode and block type to zero for SAO. Their
     * program track's actual data form is specified by SEND CUE SHEET. */
    bool sao_placeholder = write_type == 2 && track_mode == 0;
    if (!sao_placeholder && (track_mode < 4 || track_mode > 7)) return false;
    if (write_type == 2 && block_type == 0) return true;
    if (!(DATA_BLOCK_TYPES & (1u << block_type))) return false;
    return (page[8] == 0x20) == (block_type != DB_MODE1) &&
           (block_type != DB_XA_FORM1 || !(page[50] & 0x20));
}

static int32_t send_cue_sheet(const uint8_t *data, uint32_t len)
{
    if ((s_scsi.write_page[2] & 0x0F) != 2) return fail(SENSE_ILLEGAL_REQUEST, 0x2C, 0);
    if (!data || !len || len % 8) return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
    uint16_t sector_size = 0;
    uint8_t track = 0;
    for (uint32_t i = 0; i < len; i += 8) {
        const uint8_t *entry = data + i;
        if ((entry[0] & 0x0F) != 1 || entry[1] == 0 || entry[1] == 0xAA) continue;
        /* The stored layout has one data track per session. Multiple indices
         * of that track may precede its lead-out. */
        if (!(entry[0] & 0x40) || (track && track != entry[1]) || entry[1] > 99)
            return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
        track = entry[1];
        uint16_t size;
        switch (entry[3]) {
        case 0x10: size = 2048; break; /* Mode 1, drive generates EDC/ECC */
        case 0x11: size = 2352; break; /* Mode 1 complete frame */
        case 0x20: size = 2336; break; /* XA body, Form 1 validated at WRITE */
        case 0x21: size = 2352; break;
        default: return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
        }
        if ((entry[3] >= 0x20) != (s_scsi.write_page[8] == 0x20) ||
            (sector_size && size != sector_size)) return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
        sector_size = size;
    }
    if (!sector_size) return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
    s_scsi.cue_sector_size = sector_size;
    return 0;
}

int32_t scsi_out_command(const uint8_t cdb[SCSI_CDB_MAX], const uint8_t *data,
                         uint32_t len)
{
    if (!begin_command(cdb[0])) {
        return -1;
    }
    if (cdb[0] == 0x04) { /* FORMAT UNIT with parameter list */
        return format_unit(cdb, data, len);
    }
    if (cdb[0] == 0x5D) {
        uint32_t declared = ((uint32_t)cdb[6] << 16) | util_be16(cdb + 7);
        if (len != declared || len > SCSI_MAX_CUE_SHEET)
            return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
        return send_cue_sheet(data, len);
    }
    if (cdb[0] == OP_SET_STREAMING) return set_streaming(cdb, data, len);
    if (cdb[0] == OP_MODE_SELECT_6 || cdb[0] == OP_MODE_SELECT_10) {
        bool ten = cdb[0] == OP_MODE_SELECT_10;
        uint32_t declared = ten ? util_be16(cdb + 7) : cdb[4];
        if (len != declared) return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
        if (len == 0) return 0;
        uint32_t header = ten ? 8 : 4;
        if (!data || len < header) return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
        uint32_t offset = header + (ten ? util_be16(data + 6) : data[3]);
        if (offset > len) return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
        bool write_page_selected = s_scsi.write_page_selected;
        uint8_t selected[sizeof(default_write_page)];
        memcpy(selected, s_scsi.write_page, sizeof(selected));
        while (offset < len) {
            const uint8_t *page = data + offset;
            if (len - offset < 2 || page[1] + 2u > len - offset)
                return fail(SENSE_ILLEGAL_REQUEST, 0x1A, 0);
            if ((page[0] & 0x3F) == 0x05) {
                if (page[1] + 2u > sizeof(selected))
                    return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
                /* Validate supplied enum values before applying the changeable
                 * mask. A short write page retains its omitted fields. */
                memcpy(selected + 2, page + 2, page[1]);
                if (!valid_write_page(selected)) return fail(SENSE_ILLEGAL_REQUEST, 0x26, 0);
                for (unsigned i = 2; i < page[1] + 2u; i++)
                    selected[i] = (selected[i] & write_page_mask[i]) |
                                  (s_scsi.write_page[i] & ~write_page_mask[i]);
                write_page_selected = true;
            }
            offset += page[1] + 2u;
        }
        if (memcmp(s_scsi.write_page, selected, sizeof(selected))) s_scsi.cue_sector_size = 0;
        memcpy(s_scsi.write_page, selected, sizeof(selected));
        s_scsi.write_page_selected = write_page_selected;
        return 0;
    }
    return fail(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0);
}
