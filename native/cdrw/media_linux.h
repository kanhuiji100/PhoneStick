#ifndef CDRW_MEDIA_LINUX_H
#define CDRW_MEDIA_LINUX_H

#include "media.h"

/* Offline operations take the image lock and report failures through errno.
 * Creation leaves existing paths intact. Erasing restores nominal capacity. */
bool media_create_blank_offline(const char *path, uint32_t sectors);
bool media_blank_offline(const char *path);

/* Exclusive, nonblocking image lock shared with the mounted media backend.
 * Returns the image fd, or -1 with errno set (EWOULDBLOCK when occupied).
 * Use this fd for image I/O and close it to release the lock. */
int media_lock_image(const char *path, bool writable);

/* With fd locked by media_lock_image, read the logical size of a formatted
 * .cdr whose metadata has no interrupted erase or format transaction. */
bool media_reclaim_size(const char *path, int fd, uint64_t *bytes);

/* Directory for media_new_blank. Defaults to the last image's directory or . */
bool media_set_image_directory(const char *path);

#endif
