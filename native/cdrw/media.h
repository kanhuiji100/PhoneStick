#ifndef CDRW_MEDIA_H
#define CDRW_MEDIA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MEDIA_PATH_MAX 300
#define MEDIA_NAME_MAX 96
#define MEDIA_LABEL_MAX 40
#define MEDIA_MAX_SESSIONS 99u   /* one data track per CD session */

typedef enum {
    MEDIA_KIND_NONE = 0,
    MEDIA_KIND_ISO,
    MEDIA_KIND_CDRW,
} media_kind_t;

typedef enum {
    MEDIA_MODE_AUTO, /* infer from a data frame, default cooked sectors to Mode 1 */
    MEDIA_MODE1,
    MEDIA_XA_FORM1,
} media_sector_mode_t;

typedef enum { MEDIA_WRITE_OK, MEDIA_WRITE_BAD_FORMAT, MEDIA_WRITE_ERROR } media_write_result_t;

typedef struct {
    bool present;
    bool writable;          /* drive can write this medium */
    bool blank;
    bool formatted;         /* formatted CD-RW: capacity/TOC valid */
    bool complete;
    bool session_open;
    bool write_protected;
    bool ejected_by_host;
    media_kind_t kind;
    uint32_t capacity_lba;
    uint32_t nominal_lba;    /* physical/ATIP capacity for TOC lead-out */
    uint32_t data_lba;      /* first LBA past the last recorded sector */
    uint32_t nwa;
    uint32_t track_start;   /* start of the last created track */
    uint8_t session_count;  /* includes the last track while reserved/open */
    uint32_t session_starts[MEDIA_MAX_SESSIONS]; /* indexed by session number - 1 */
    bool session_xa[MEDIA_MAX_SESSIONS]; /* XA Form 1/20h or Mode 1/00h */
    uint32_t generation;
    uint32_t write_count;
    uint32_t read_count;
    char path[MEDIA_PATH_MAX];
    char name[MEDIA_NAME_MAX];
    char label[MEDIA_LABEL_MAX];
} media_status_t;

bool media_init(void);
void media_shutdown(void);

const media_status_t *media_get(void);
bool media_load(const char *path);
bool media_reload(void);
bool media_eject(void);
bool media_is_present(void);

/* Create a new preallocated blank rewritable image and insert it. */
bool media_create_blank(const char *path, uint32_t sectors);
bool media_new_blank(char *out_path, size_t out_path_size);

/* Data path used by SCSI READ/WRITE. */
bool media_can_write(uint32_t lba, uint32_t blocks);
bool media_read_blocks(uint32_t lba, void *dst, uint32_t blocks);
media_write_result_t media_write_sectors(uint32_t lba, const void *src, uint32_t blocks,
                                        uint32_t source_size, media_sector_mode_t mode);

bool media_blank(void);
bool media_format(void);
bool media_format_capacity(uint32_t blocks);
bool media_is_formatted(void);
typedef enum {
    MEDIA_IDLE,
    MEDIA_FORMATTING,
    MEDIA_ERASING,
    MEDIA_FORMAT_ERROR,
} media_operation_t;
media_operation_t media_operation(void);
uint16_t media_operation_progress(void); /* MMC fixed-format sense, scale 0..65535 */
bool media_start_operation(media_operation_t op, uint32_t blocks);
/* Advance one storage step. A failed operation can be retried or ejected. */
void media_step_operation(void);
bool media_close_session(bool finalize);
bool media_reserve_track(uint32_t lba, uint32_t blocks, bool xa);
bool media_sync(void);
bool media_save_meta(void);

uint32_t media_default_capacity_lba(void);

#endif
