#ifndef CDRW_SCSI_H
#define CDRW_SCSI_H

#include <stdbool.h>
#include <stdint.h>

#include "media.h"

#define SCSI_SECTOR_SIZE 2048u
#define SCSI_CDB_MAX 16u
/* Full TOC header, up to five descriptors per session, and one C0 descriptor. */
#define SCSI_MAX_IN_RESPONSE (4u + (5u * MEDIA_MAX_SESSIONS + 1u) * 11u)
/* Largest advertised cue sheet. MODE SELECT can instead use its full 16-bit list. */
#define SCSI_MAX_CUE_SHEET 1024u
#define SCSI_MAX_OUT_PARAMS UINT16_MAX

/* Media fields hold counts and exclusive ends, so the last backed LBA is
 * 0xfffffffe. LBA replies report the full extent. CD MSF and ATIP fields
 * saturate at their format limits. Hosts using only classic CD addressing
 * or filesystems with narrower address fields may expose a smaller extent. */
#define SCSI_MAX_MEDIA_BYTES ((uint64_t)UINT32_MAX * SCSI_SECTOR_SIZE)

typedef struct {
    uint8_t key;
    uint8_t asc;
    uint8_t ascq;
} scsi_sense_t;

void scsi_init(void);
void scsi_task(void); /* advance a pending IMMED operation between USB polls */
void scsi_bot_reset(void);

/* Data-in commands, including zero-data commands. Returns the number of
 * bytes written, or -1 on CHECK CONDITION. Limit cap to the buffer size and
 * the transport's requested length so a short event poll keeps its event. */
int32_t scsi_in_command(const uint8_t cdb[SCSI_CDB_MAX], uint8_t *buf, uint32_t cap);

/* Commands with a data-out parameter list (MODE SELECT, ...). */
int32_t scsi_out_command(const uint8_t cdb[SCSI_CDB_MAX], const uint8_t *data,
                         uint32_t len);

bool scsi_is_read_command(uint8_t opcode);
bool scsi_is_write_command(uint8_t opcode);

/* Validate sector commands (READ/WRITE 10/12 and cooked READ CD).
 * Transport streams the returned sector counts in whole-sector chunks. */
bool scsi_read_params(const uint8_t cdb[SCSI_CDB_MAX], uint32_t *lba, uint32_t *blocks);
bool scsi_write_params(const uint8_t cdb[SCSI_CDB_MAX], uint32_t data_len,
                       uint32_t *lba, uint32_t *blocks, uint32_t *source_block_size,
                       bool *discard);
bool scsi_write_data(uint32_t lba, const void *data, uint32_t blocks, uint32_t source_size);

typedef struct {
    uint32_t lba;
    uint32_t blocks;
    uint32_t source_block_size;
    uint8_t discard;
    uint8_t reason;   /* internal */
} scsi_write_debug_t;

const scsi_write_debug_t *scsi_write_debug(void);
void scsi_set_sense(uint8_t key, uint8_t asc, uint8_t ascq);

const scsi_sense_t *scsi_get_sense(void);
bool scsi_ua_pending(void);
bool scsi_media_locked(void);
void scsi_set_serial(const char *serial);

void scsi_notify_media_change(bool inserted);
void scsi_notify_media_event(uint8_t event_code);

#endif
