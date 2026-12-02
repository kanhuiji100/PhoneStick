#ifndef CDRW_MEDIA_META_H
#define CDRW_MEDIA_META_H

#include <stdint.h>

/*
 * Sidecar metadata for a writable raw CD-RW image.  It lives next to the
 * image as "<image>.meta" and is intentionally tiny, fixed-layout and
 * little-endian so the Python tooling can produce exactly the same format.
 *
 * The image itself contains only 2048-byte user sectors.  Metadata never
 * changes the exposed optical capacity.
 */
#define CDRW_META_MAGIC "RPCDRW01"
#define CDRW_META_VERSION 2u         /* 0 or 1 track, including fixed-packet discs */
#define CDRW_META_VERSION_SESSIONS 3u
/* V4 uses the v3 table for 1..99 sequential tracks. Bit 31 of each start
 * identifies XA Form 1 / session format 20h. Clear denotes Mode 1 / 00h. */
#define CDRW_META_VERSION_XA 4u
#define CDRW_META_XA_BIT UINT32_C(0x80000000)
#define CDRW_META_SIZE 48u

/* V3 uses the same 44-byte prefix. reserved[0] holds the track count (2..99).
 * That many little-endian uint32_t start LBAs follow the prefix, in order.
 * A trailing CRC32 covers the prefix and all start LBAs. The final track may
 * start at data_lba only while an empty reservation is open. The first start
 * is normally zero but can retain a nonzero track_start from a legacy disc. */

enum {
    CDRW_META_FLAG_BLANK = 1u << 0,
    CDRW_META_FLAG_COMPLETE = 1u << 1,
    CDRW_META_FLAG_SESSION_OPEN = 1u << 2,
    CDRW_META_FLAG_WRITE_PROTECTED = 1u << 3,
    CDRW_META_FLAG_FORMATTED = 1u << 4,
    CDRW_META_FLAG_REINITIALIZE = 1u << 5, /* interrupted FORMAT/BLANK */
};

typedef struct __attribute__((packed)) {
    char magic[8];
    uint16_t version;
    uint16_t flags;
    uint32_t capacity_lba;
    uint32_t data_lba;     /* first LBA after recorded data (lead-out) */
    uint32_t nwa;          /* next writable address */
    uint32_t track_start;
    uint32_t reserved[4];
    uint32_t crc;          /* CRC32 of the preceding 44 bytes */
} cdrw_meta_t;

#endif
