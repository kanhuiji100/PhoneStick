#ifndef PHONESTICK_UDF_RECLAIM_H
#define PHONESTICK_UDF_RECLAIM_H

#include <stdint.h>

/*
 * Punch free space in a raw 2048-byte-sector UDF 2.01 image. The caller
 * must hold an exclusive lock and keep the backing file offline and stable.
 * image_size is the exposed volume size and may exclude a backing-file tail.
 *
 * Returns 0 or a negative errno. *reclaimed is the number of logical bytes
 * covered by successful punch operations, including any pre-existing holes.
 * Validation completes before punching. On an I/O error during punching,
 * *reclaimed retains the count from completed operations.
 */
int udf_reclaim(int fd, uint64_t image_size, uint64_t *reclaimed);

#endif
