#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include "udf_reclaim.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ECMA-167 parts 3 and 4, with the UDF 2.01 restrictions on rewritable media. */
enum {
    SECTOR = 2048,
    TAG_SIZE = 16,
    TAG_PVD = 1,
    TAG_ANCHOR = 2,
    TAG_IUVD = 4,
    TAG_PD = 5,
    TAG_LVD = 6,
    TAG_USD = 7,
    TAG_TD = 8,
    TAG_LVID = 9,
    TAG_FSD = 256,
    TAG_AED = 258,
    TAG_FE = 261,
    TAG_USE = 263,
    TAG_SBD = 264,
    TAG_EFE = 266,
    VDS_MAP_OFFSET = 440,
    CDRW_PACKET = 32,
    MAX_VOLUME_EXTENTS = 32,
    MAX_SEQUENCE_BLOCKS = 4096,
    MAX_BITMAP_BYTES = 64 * 1024 * 1024,
};

#define AD_LENGTH_MASK UINT32_C(0x3fffffff)
#define SPARE_DEFECTIVE UINT32_C(0xfffffff0)

struct extent {
    uint32_t start;
    uint32_t blocks;
};

struct sparing_entry {
    uint32_t original;
    uint32_t mapped;
};

struct volume {
    int fd;
    uint32_t sectors;
    struct extent part;
    struct extent volume_used[MAX_VOLUME_EXTENTS];
    size_t volume_used_count;
    uint16_t packet;
    struct sparing_entry *sparing;
    size_t remap_count;
    uint8_t *free_bits;
    uint8_t *metadata_bits;
    size_t bitmap_bytes;
};

struct vds {
    uint8_t pvd[512];
    uint8_t pd[512];
    uint8_t lvd[SECTOR];
};

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16;
}

static bool all_zero(const uint8_t *p, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

static uint16_t descriptor_crc(const uint8_t *p, size_t count)
{
    uint16_t crc = 0;

    for (size_t i = 0; i < count; ++i) {
        crc = (uint16_t)(crc ^ (unsigned)p[i] << 8);
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    return crc;
}

static bool valid_tag(const uint8_t *d, size_t bytes, size_t covered,
                      uint16_t id, uint32_t location)
{
    uint8_t checksum = 0;
    size_t length = get16(d + 10);

    if (get16(d) != id || (get16(d + 2) != 2 && get16(d + 2) != 3) ||
        d[5] || get32(d + 12) != location || length > bytes - TAG_SIZE ||
        length + TAG_SIZE < covered)
        return false;
    for (size_t i = 0; i < TAG_SIZE; ++i) {
        if (i != 4)
            checksum = (uint8_t)(checksum + d[i]);
    }
    return d[4] == checksum && get16(d + 8) == descriptor_crc(d + TAG_SIZE, length);
}

static bool entity_id(const uint8_t *entity, const char *id)
{
    size_t len = strlen(id);

    return entity[0] == 0 && !memcmp(entity + 1, id, len) &&
           all_zero(entity + 1 + len, 23 - len);
}

static int read_sector_bytes(const struct volume *v, uint32_t sector,
                             uint8_t *buf, size_t size)
{
    uint64_t offset = (uint64_t)sector * SECTOR;

    if (sector >= v->sectors || size > (uint64_t)(v->sectors - sector) * SECTOR)
        return -EUCLEAN;
    while (size != 0) {
        ssize_t n = pread(v->fd, buf, size, (off_t)offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EIO;
        offset += (size_t)n;
        buf += n;
        size -= (size_t)n;
    }
    return 0;
}

static bool extent_fits(struct extent range, uint32_t limit)
{
    return range.blocks != 0 && range.start < limit && range.blocks <= limit - range.start;
}

static bool overlaps(struct extent a, struct extent b)
{
    return a.start < (uint64_t)b.start + b.blocks && b.start < (uint64_t)a.start + a.blocks;
}

static uint32_t sectors_for(uint32_t bytes)
{
    return (uint32_t)(((uint64_t)bytes + SECTOR - 1) / SECTOR);
}

static int decode_extent(const uint8_t *desc, struct extent *range)
{
    uint32_t bytes = get32(desc);

    if (!bytes || bytes % SECTOR || bytes > AD_LENGTH_MASK)
        return -EUCLEAN;
    *range = (struct extent){get32(desc + 4), bytes / SECTOR};
    return 0;
}

static bool overlaps_volume_metadata(const struct volume *v, struct extent range)
{
    for (size_t i = 0; i < v->volume_used_count; ++i) {
        if (overlaps(range, v->volume_used[i]))
            return true;
    }
    return false;
}

static int reserve_volume_extent(struct volume *v, struct extent range, bool may_overlap_partition)
{
    if (!extent_fits(range, v->sectors) || overlaps_volume_metadata(v, range) ||
        (!may_overlap_partition && v->part.blocks && overlaps(range, v->part)))
        return -EUCLEAN;
    if (v->volume_used_count == MAX_VOLUME_EXTENTS)
        return -EOPNOTSUPP;
    v->volume_used[v->volume_used_count++] = range;
    return 0;
}

static int read_recognition_sequence(struct volume *v)
{
    static const char ids[][6] = {"BEA01", "NSR03", "TEA01"};
    uint8_t d[SECTOR];

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        int ret = read_sector_bytes(v, 16 + (uint32_t)i, d, sizeof(d));
        if (ret < 0)
            return ret;
        if (d[0] || memcmp(d + 1, ids[i], 5) || d[6] != 1)
            return -EOPNOTSUPP;
    }
    return reserve_volume_extent(v, (struct extent){0, 19}, false);
}

static int read_anchors(struct volume *v, struct extent *main, struct extent *reserve)
{
    uint8_t d[SECTOR];
    uint8_t locations[16];
    uint32_t anchors[] = {256, v->sectors - 257, v->sectors - 1};
    bool tail = false;

    for (size_t i = 0; i < sizeof(anchors) / sizeof(anchors[0]); ++i) {
        uint32_t sector = anchors[i];
        int ret;

        if (i != 0 && sector == anchors[0])
            continue;
        ret = read_sector_bytes(v, sector, d, sizeof(d));
        if (ret < 0)
            return ret;
        if (i != 0 && get16(d) != TAG_ANCHOR)
            continue;
        if (!valid_tag(d, sizeof(d), 512, TAG_ANCHOR, sector))
            return -EUCLEAN;
        ret = reserve_volume_extent(v, (struct extent){sector, 1}, false);
        if (ret < 0)
            return ret;
        if (i == 0) {
            memcpy(locations, d + 16, sizeof(locations));
        } else {
            if (memcmp(locations, d + 16, sizeof(locations)))
                return -EUCLEAN;
            tail = true;
        }
    }
    if (!tail || decode_extent(locations, main) || decode_extent(locations + 8, reserve))
        return -EUCLEAN;
    return 0;
}

static int read_vds(struct volume *v, struct extent range, struct vds *seq)
{
    uint8_t d[SECTOR];
    int ret = reserve_volume_extent(v, range, false);

    if (ret < 0)
        return ret;
    if (range.blocks > MAX_SEQUENCE_BLOCKS)
        return -EOPNOTSUPP;

    for (uint32_t i = 0; i < range.blocks; ++i) {
        uint32_t sector = range.start + i;
        uint8_t *copy = NULL;
        size_t covered;
        uint16_t id;

        ret = read_sector_bytes(v, sector, d, sizeof(d));
        if (ret < 0)
            return ret;
        id = get16(d);
        switch (id) {
        case TAG_PVD:
            covered = sizeof(seq->pvd);
            copy = seq->pvd;
            break;
        case TAG_PD:
            covered = sizeof(seq->pd);
            copy = seq->pd;
            break;
        case TAG_LVD:
            if (get32(d + 264) > sizeof(d) - VDS_MAP_OFFSET)
                return -EUCLEAN;
            covered = VDS_MAP_OFFSET + get32(d + 264);
            copy = seq->lvd;
            break;
        case TAG_USD:
            if (get32(d + 20) > (sizeof(d) - 24) / 8)
                return -EUCLEAN;
            covered = 24 + 8 * get32(d + 20);
            break;
        case TAG_IUVD:
        case TAG_TD:
            covered = 512;
            break;
        default:
            return -EOPNOTSUPP;
        }
        if (!valid_tag(d, sizeof(d), covered, id, sector))
            return -EUCLEAN;
        if (id == TAG_TD)
            return get16(seq->pvd) && get16(seq->pd) && get16(seq->lvd) ? 0 : -EUCLEAN;
        if (copy) {
            if (get16(copy))
                return -EOPNOTSUPP;
            memcpy(copy, d, covered);
        }
    }
    return -EUCLEAN;
}

static int read_volume(struct volume *v, struct vds *main)
{
    struct vds reserve = {0};
    struct extent main_range, reserve_range;
    const uint8_t *pvd = main->pvd;
    const uint8_t *pd = main->pd;
    const uint8_t *lvd = main->lvd;
    int ret = read_recognition_sequence(v);

    if (ret == 0)
        ret = read_anchors(v, &main_range, &reserve_range);
    if (ret == 0)
        ret = read_vds(v, main_range, main);
    if (ret == 0)
        ret = read_vds(v, reserve_range, &reserve);
    if (ret < 0)
        return ret;
    if (memcmp(pvd + TAG_SIZE, reserve.pvd + TAG_SIZE, sizeof(main->pvd) - TAG_SIZE) ||
        memcmp(pd + TAG_SIZE, reserve.pd + TAG_SIZE, sizeof(main->pd) - TAG_SIZE) ||
        memcmp(lvd + TAG_SIZE, reserve.lvd + TAG_SIZE, sizeof(main->lvd) - TAG_SIZE))
        return -EUCLEAN;

    if (get16(pvd + 56) != 1 || get16(pvd + 58) != 1 || !all_zero(pvd + 328, 16) ||
        get16(pd + 20) != 1 || !entity_id(pd + 24, "+NSR03") ||
        (get32(pd + 184) != 3 && get32(pd + 184) != 4) ||
        get32(lvd + 212) != SECTOR || !entity_id(lvd + 216, "*OSTA UDF Compliant") ||
        get16(lvd + 240) != 0x0201 || lvd[242] || get32(lvd + 268) != 1)
        return -EOPNOTSUPP;

    v->part = (struct extent){get32(pd + 188), get32(pd + 192)};
    if (!extent_fits(v->part, v->sectors) || overlaps_volume_metadata(v, v->part))
        return -EUCLEAN;
    return 0;
}

static int read_integrity_sequence(struct volume *v, const uint8_t *first_extent,
                                   uint32_t *free_blocks)
{
    uint8_t d[SECTOR];
    uint8_t next[8];
    uint32_t integrity, recorded_size;

    memcpy(next, first_extent, sizeof(next));
    do {
        struct extent range;
        bool found = false;
        int ret = decode_extent(next, &range);

        if (ret == 0)
            ret = reserve_volume_extent(v, range, false);
        if (ret < 0)
            return ret;
        if (range.blocks > MAX_SEQUENCE_BLOCKS)
            return -EOPNOTSUPP;
        for (uint32_t i = 0; i < range.blocks; ++i) {
            uint32_t location = range.start + i;
            uint32_t impl;

            ret = read_sector_bytes(v, location, d, sizeof(d));
            if (ret < 0)
                return ret;
            if (get16(d) == TAG_TD) {
                if (!valid_tag(d, sizeof(d), 512, TAG_TD, location))
                    return -EUCLEAN;
                break;
            }
            if (all_zero(d, sizeof(d))) {
                /* Accept unwritten end padding only when nothing follows it. */
                while (++i < range.blocks) {
                    ret = read_sector_bytes(v, range.start + i, d, sizeof(d));
                    if (ret < 0)
                        return ret;
                    if (!all_zero(d, sizeof(d)))
                        return -EUCLEAN;
                }
                break;
            }
            impl = get32(d + 76);
            if (get32(d + 72) != 1 || impl < 46 || impl > SECTOR - 88 ||
                !valid_tag(d, sizeof(d), 88 + impl, TAG_LVID, location))
                return -EUCLEAN;
            integrity = get32(d + 28);
            if (integrity > 1)
                return -EUCLEAN;
            if (get16(d + 128) > 0x0201 || get16(d + 130) > 0x0201)
                return -EOPNOTSUPP;
            *free_blocks = get32(d + 80);
            recorded_size = get32(d + 84);
            memcpy(next, d + 32, sizeof(next));
            found = true;
        }
        if (!found)
            return -EUCLEAN;
    } while (get32(next));

    if (get32(next + 4) || integrity != 1 || recorded_size != v->part.blocks ||
        *free_blocks > recorded_size)
        return -EUCLEAN;
    return 0;
}

static bool bit_is_set(const uint8_t *map, uint32_t block)
{
    return (map[block / 8] & (1u << (block % 8))) != 0;
}

static void set_bit(uint8_t *map, uint32_t block)
{
    map[block / 8] |= (uint8_t)(1u << (block % 8));
}

static int reserve_partition_extent(struct volume *v, struct extent range)
{
    if (!extent_fits(range, v->part.blocks))
        return -EUCLEAN;
    for (uint32_t i = 0; i < range.blocks; ++i) {
        uint32_t block = range.start + i;
        if (bit_is_set(v->metadata_bits, block))
            return -EUCLEAN;
        set_bit(v->metadata_bits, block);
    }
    return 0;
}

static uint32_t physical_sector(const struct volume *v, uint32_t block)
{
    if (v->remap_count) {
        uint32_t packet_start = block - block % v->packet;
        size_t lo = 0, hi = v->remap_count;

        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            uint32_t original = v->sparing[mid].original;

            if (original == packet_start)
                return v->sparing[mid].mapped + block - packet_start;
            if (original < packet_start)
                lo = mid + 1;
            else
                hi = mid;
        }
    }
    return v->part.start + block;
}

static int compare_u32(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static int parse_sparing_table(struct volume *v, const uint8_t *table, size_t entries)
{
    uint32_t *destinations;
    uint32_t previous = 0;
    int ret = -EUCLEAN;

    if (!entries)
        return 0;
    destinations = malloc(entries * sizeof(*destinations));
    v->sparing = malloc(entries * sizeof(*v->sparing));
    if (!destinations || !v->sparing) {
        ret = -ENOMEM;
        goto out;
    }

    for (size_t i = 0; i < entries; ++i) {
        const uint8_t *entry = table + 56 + 8 * i;
        uint32_t original = get32(entry);
        uint32_t mapped = get32(entry + 4);
        struct extent spare = {mapped, v->packet};

        if ((i && original < previous) || mapped % v->packet ||
            !extent_fits(spare, v->sectors) || overlaps_volume_metadata(v, spare))
            goto out;
        if (original < SPARE_DEFECTIVE) {
            if ((i && original == previous) || original % v->packet ||
                !extent_fits((struct extent){original, v->packet}, v->part.blocks))
                goto out;
            v->sparing[v->remap_count++] = (struct sparing_entry){original, mapped};
        } else if (original != SPARE_DEFECTIVE && original != UINT32_MAX) {
            goto out;
        }
        destinations[i] = mapped;
        previous = original;
    }

    qsort(destinations, entries, sizeof(*destinations), compare_u32);
    for (size_t i = 0; i < entries; ++i) {
        uint32_t mapped = destinations[i];
        if (i && mapped == destinations[i - 1])
            goto out;
        /* If sparing space is in the partition, its direct alias is reserved. */
        if (overlaps(v->part, (struct extent){mapped, v->packet}) &&
            (mapped < v->part.start ||
             reserve_partition_extent(v, (struct extent){mapped - v->part.start, v->packet}) < 0))
            goto out;
    }
    ret = 0;
out:
    free(destinations);
    return ret;
}

static int read_sparing_tables(struct volume *v, const uint8_t *map)
{
    uint8_t *table, *copy;
    uint32_t bytes = get32(map + 44);
    unsigned count = map[42];
    uint16_t entries = 0;
    int ret = -EUCLEAN;

    v->packet = get16(map + 40);
    if (v->packet != CDRW_PACKET || v->part.start % v->packet || v->part.blocks % v->packet ||
        count < 1 || count > 4 || map[43] || bytes < 56 || bytes > (uint32_t)v->packet * SECTOR)
        return -EUCLEAN;
    if (!all_zero(map + 48 + 4 * count, 16 - 4 * count))
        return -EUCLEAN;

    for (unsigned i = 0; i < count; ++i) {
        uint32_t sector = get32(map + 48 + 4 * i);
        struct extent range = {sector, sectors_for(bytes)};

        if (sector % v->packet + range.blocks > v->packet)
            return -EUCLEAN;
        for (unsigned j = 0; j < i; ++j) {
            if (sector / v->packet == get32(map + 48 + 4 * j) / v->packet)
                return -EUCLEAN;
        }
        ret = reserve_volume_extent(v, range, true);
        if (ret < 0)
            return ret;
        if (overlaps(range, v->part)) {
            if (sector < v->part.start)
                return -EUCLEAN;
            ret = reserve_partition_extent(v, (struct extent){sector - v->part.start, range.blocks});
            if (ret < 0)
                return ret;
        }
    }

    table = malloc((size_t)bytes * 2);
    if (!table)
        return -ENOMEM;
    copy = table + bytes;
    for (unsigned i = 0; i < count; ++i) {
        uint8_t *d = i == 0 ? table : copy;
        uint32_t sector = get32(map + 48 + 4 * i);
        uint16_t n;

        ret = read_sector_bytes(v, sector, d, bytes);
        if (ret < 0)
            goto out;
        n = get16(d + 48);
        if (!valid_tag(d, bytes, 56 + (size_t)n * 8, 0, sector) ||
            !entity_id(d + 16, "*UDF Sparing Table") || get16(d + 50) ||
            (i && (n != entries || memcmp(table + TAG_SIZE, d + TAG_SIZE, 40 + (size_t)n * 8)))) {
            ret = -EUCLEAN;
            goto out;
        }
        entries = n;
    }
    ret = parse_sparing_table(v, table, entries);
out:
    free(table);
    return ret;
}

static int read_partition_map(struct volume *v, const uint8_t *lvd, uint16_t part_number)
{
    const uint8_t *map = lvd + VDS_MAP_OFFSET;
    uint32_t map_bytes = get32(lvd + 264);

    if (map_bytes == 6 && map[0] == 1 && map[1] == 6) {
        if (get16(map + 2) != 1 || get16(map + 4) != part_number)
            return -EUCLEAN;
        return 0;
    }
    if (map_bytes != 64 || map[0] != 2 || map[1] != 64 || get16(map + 2) ||
        !entity_id(map + 4, "*UDF Sparable Partition"))
        return -EOPNOTSUPP;
    if (get16(map + 36) != 1 || get16(map + 38) != part_number)
        return -EUCLEAN;
    return read_sparing_tables(v, map);
}

static int load_bitmap(struct volume *v, struct extent range)
{
    size_t bytes = 24 + v->bitmap_bytes;
    uint8_t *d;
    size_t remaining = bytes;
    int ret;

    if (range.blocks != sectors_for((uint32_t)bytes))
        return -EUCLEAN;
    ret = reserve_partition_extent(v, range);
    if (ret < 0)
        return ret;
    d = malloc(bytes);
    if (!d)
        return -ENOMEM;

    for (uint32_t i = 0; i < range.blocks; ++i) {
        size_t count = remaining < SECTOR ? remaining : SECTOR;
        ret = read_sector_bytes(v, physical_sector(v, range.start + i), d + (size_t)i * SECTOR, count);
        if (ret < 0)
            goto out;
        remaining -= count;
    }
    /* UDF allows omitted bitmap CRCs. Some formatters CRC just its header. */
    if (!valid_tag(d, bytes, get16(d + 10) ? 24 : TAG_SIZE, TAG_SBD, range.start) ||
        get32(d + 16) != v->part.blocks || get32(d + 20) != v->bitmap_bytes ||
        (v->part.blocks % 8 && d[bytes - 1] >> (v->part.blocks % 8))) {
        ret = -EUCLEAN;
        goto out;
    }
    for (size_t i = 0; i < v->bitmap_bytes; ++i) {
        if (v->free_bits[i] & d[24 + i]) {
            ret = -EUCLEAN;
            goto out;
        }
        v->free_bits[i] |= d[24 + i];
    }
    ret = 0;
out:
    free(d);
    return ret;
}

static int load_table(struct volume *v, struct extent range)
{
    uint8_t d[SECTOR];
    uint32_t location = range.start;
    uint32_t previous_end = 0;
    uint16_t id = TAG_USE;

    if (range.blocks != 1)
        return -EOPNOTSUPP;
    for (;;) {
        size_t header = id == TAG_USE ? 40 : 24;
        uint32_t length, next = 0;
        bool continued = false;
        int ret = reserve_partition_extent(v, (struct extent){location, 1});

        if (ret < 0)
            return ret;
        ret = read_sector_bytes(v, physical_sector(v, location), d, sizeof(d));
        if (ret < 0)
            return ret;
        length = get32(d + header - 4);
        if (length % 8 || length > SECTOR - header ||
            !valid_tag(d, sizeof(d), header + length, id, location))
            return -EUCLEAN;
        if (id == TAG_USE && (get16(d + 20) != 4 || d[27] != 1 || (get16(d + 34) & 7)))
            return -EOPNOTSUPP;

        for (size_t i = header; i < header + length; i += 8) {
            uint32_t extent_length = get32(d + i);
            uint32_t type = extent_length >> 30;
            uint32_t bytes = extent_length & AD_LENGTH_MASK;
            struct extent free = {get32(d + i + 4), bytes / SECTOR};

            if (type == 3) {
                if (bytes != SECTOR || i + 8 != header + length)
                    return -EUCLEAN;
                next = free.start;
                continued = true;
                continue;
            }
            if (type != 1 || bytes % SECTOR || free.start < previous_end ||
                !extent_fits(free, v->part.blocks))
                return -EUCLEAN;
            previous_end = free.start + free.blocks;
            for (uint32_t block = free.start; block < previous_end; ++block) {
                if (bit_is_set(v->free_bits, block))
                    return -EUCLEAN;
                set_bit(v->free_bits, block);
            }
        }
        if (!continued)
            return 0;
        location = next;
        id = TAG_AED;
    }
}

static int read_free_space(struct volume *v, const uint8_t *partition_header)
{
    const size_t table_offsets[] = {0, 24};
    const size_t bitmap_offsets[] = {8, 32};
    bool tables = get32(partition_header) || get32(partition_header + 24);
    bool bitmaps = get32(partition_header + 8) || get32(partition_header + 32);

    if (tables == bitmaps || !all_zero(partition_header + 16, 8))
        return -EOPNOTSUPP;
    for (size_t i = 0; i < 2; ++i) {
        const uint8_t *desc = partition_header + (tables ? table_offsets[i] : bitmap_offsets[i]);
        const uint8_t *unused = partition_header + (tables ? bitmap_offsets[i] : table_offsets[i]);
        struct extent range;
        int ret;

        if (!all_zero(unused, 8))
            return -EUCLEAN;
        if (all_zero(desc, 8))
            continue;
        ret = decode_extent(desc, &range);
        if (ret == 0)
            ret = tables ? load_table(v, range) : load_bitmap(v, range);
        if (ret < 0)
            return ret;
    }
    return 0;
}

static int read_partition_desc(struct volume *v, const uint8_t *ad, uint8_t *d)
{
    struct extent range;
    int ret = decode_extent(ad, &range);

    if (ret < 0 || get16(ad + 8) != 0)
        return -EUCLEAN;
    ret = reserve_partition_extent(v, range);
    if (ret < 0)
        return ret;
    return read_sector_bytes(v, physical_sector(v, range.start), d, SECTOR);
}

static int reserve_directory_blocks(struct volume *v, const uint8_t *ads,
                                    size_t length, size_t width, uint64_t information_length)
{
    uint8_t d[SECTOR];
    uint64_t bytes_reserved = 0;

    for (;;) {
        bool continued = false;
        uint32_t next;

        if (length % width)
            return -EUCLEAN;
        for (size_t i = 0; i < length; i += width) {
            uint32_t extent_length = get32(ads + i);
            uint32_t type = extent_length >> 30;
            uint32_t bytes = extent_length & AD_LENGTH_MASK;
            uint32_t location = get32(ads + i + 4);
            int ret;

            if (width == 16 && get16(ads + i + 8) != 0)
                return -EUCLEAN;
            if (type == 3) {
                if (bytes != SECTOR || i + width != length)
                    return -EUCLEAN;
                next = location;
                continued = true;
                break;
            }
            if (type > 1)
                return -EUCLEAN;
            ret = reserve_partition_extent(v, (struct extent){location, sectors_for(bytes)});
            if (ret < 0)
                return ret;
            bytes_reserved += bytes;
        }
        if (!continued)
            return bytes_reserved >= information_length ? 0 : -EUCLEAN;

        int ret = reserve_partition_extent(v, (struct extent){next, 1});
        if (ret == 0)
            ret = read_sector_bytes(v, physical_sector(v, next), d, sizeof(d));
        if (ret < 0)
            return ret;
        length = get32(d + 20);
        if (length > SECTOR - 24 || !valid_tag(d, sizeof(d), 24 + length, TAG_AED, next))
            return -EUCLEAN;
        ads = d + 24;
    }
}

static int check_directory_icb(struct volume *v, const uint8_t *ad, uint8_t type)
{
    uint8_t d[SECTOR];
    size_t header;
    uint64_t allocation_offset, descriptor_size, information_length;
    uint32_t allocation_length;
    uint16_t id, ad_type;
    int ret = read_partition_desc(v, ad, d);

    if (ret < 0)
        return ret;
    id = get16(d);
    if (id != TAG_FE && id != TAG_EFE)
        return -EUCLEAN;
    header = id == TAG_FE ? 176 : 216;
    allocation_offset = header + (uint64_t)get32(d + header - 8);
    allocation_length = get32(d + header - 4);
    descriptor_size = allocation_offset + allocation_length;
    if (d[27] != type || descriptor_size > sizeof(d) ||
        !valid_tag(d, sizeof(d), (size_t)descriptor_size, id, get32(ad + 4)))
        return -EUCLEAN;
    information_length = get32(d + 56) | (uint64_t)get32(d + 60) << 32;
    ad_type = get16(d + 34) & 7;
    if (ad_type == 3)
        return information_length == allocation_length ? 0 : -EUCLEAN;
    if (ad_type > 1)
        return -EOPNOTSUPP;
    return reserve_directory_blocks(v, d + allocation_offset, allocation_length,
                                    ad_type == 0 ? 8 : 16, information_length);
}

static int check_fileset(struct volume *v, const uint8_t *lvd)
{
    uint8_t d[SECTOR];
    const uint8_t *ad = lvd + 248;
    int ret = read_partition_desc(v, ad, d);

    if (ret < 0)
        return ret;
    if (!valid_tag(d, sizeof(d), 512, TAG_FSD, get32(ad + 4)) ||
        !entity_id(d + 416, "*OSTA UDF Compliant") || get16(d + 440) != 0x0201 ||
        d[442] || !all_zero(d + 448, 16))
        return -EUCLEAN;
    ret = check_directory_icb(v, d + 400, 4);
    if (ret == 0 && !all_zero(d + 464, 16))
        ret = check_directory_icb(v, d + 464, 13);
    return ret;
}

static int check_free_space(const struct volume *v, uint32_t expected)
{
    uint32_t count = 0;

    for (size_t i = 0; i < v->bitmap_bytes; ++i) {
        if (v->free_bits[i] & v->metadata_bits[i])
            return -EUCLEAN;
        count += (unsigned)__builtin_popcount((unsigned)v->free_bits[i]);
    }
    return count == expected ? 0 : -EUCLEAN;
}

static int punch_range(const struct volume *v, uint32_t start, uint32_t blocks,
                       uint64_t *reclaimed)
{
    uint64_t bytes = (uint64_t)blocks * SECTOR;
    int ret;

    do {
        ret = fallocate(v->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        (off_t)((uint64_t)start * SECTOR), (off_t)bytes);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0)
        return -errno;
    *reclaimed += bytes;
    return 0;
}

static int punch_free_space(const struct volume *v, uint64_t *reclaimed)
{
    struct extent run = {0};

    for (uint32_t block = 0; block < v->part.blocks; ++block) {
        uint32_t sector;
        int ret;

        if (!bit_is_set(v->free_bits, block))
            continue;
        sector = physical_sector(v, block);
        if (run.blocks && sector == run.start + run.blocks) {
            ++run.blocks;
            continue;
        }
        if (run.blocks) {
            ret = punch_range(v, run.start, run.blocks, reclaimed);
            if (ret < 0)
                return ret;
        }
        run = (struct extent){sector, 1};
    }
    return run.blocks ? punch_range(v, run.start, run.blocks, reclaimed) : 0;
}

int udf_reclaim(int fd, uint64_t image_size, uint64_t *reclaimed)
{
    struct volume v = {.fd = fd};
    struct vds seq = {0};
    struct stat st;
    uint32_t free_blocks = 0;
    int ret;

    if (!reclaimed)
        return -EINVAL;
    *reclaimed = 0;
    if (image_size % SECTOR || image_size / SECTOR <= 257 || image_size / SECTOR > UINT32_MAX)
        return -EINVAL;
    if (fstat(fd, &st) < 0)
        return -errno;
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size < image_size)
        return -EINVAL;
    v.sectors = (uint32_t)(image_size / SECTOR);

    ret = read_volume(&v, &seq);
    if (ret == 0)
        ret = read_integrity_sequence(&v, seq.lvd + 432, &free_blocks);
    if (ret < 0)
        return ret;
    v.bitmap_bytes = (size_t)(((uint64_t)v.part.blocks + 7) / 8);
    if (v.bitmap_bytes > MAX_BITMAP_BYTES)
        return -EOPNOTSUPP;
    v.free_bits = calloc(v.bitmap_bytes, 1);
    v.metadata_bits = calloc(v.bitmap_bytes, 1);
    if (!v.free_bits || !v.metadata_bits) {
        ret = -ENOMEM;
        goto out;
    }

    ret = read_partition_map(&v, seq.lvd, get16(seq.pd + 22));
    if (ret == 0)
        ret = read_free_space(&v, seq.pd + 56);
    if (ret == 0)
        ret = check_fileset(&v, seq.lvd);
    if (ret == 0)
        ret = check_free_space(&v, free_blocks);
    if (ret == 0)
        ret = punch_free_space(&v, reclaimed);
out:
    free(v.sparing);
    free(v.metadata_bits);
    free(v.free_bits);
    return ret;
}
