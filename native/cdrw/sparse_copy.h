#ifndef PHONESTICK_CDRW_SPARSE_COPY_H
#define PHONESTICK_CDRW_SPARSE_COPY_H

/* Copy an optical image to an empty staging file. A null source reads stdin. */
int sparse_copy_image(const char *stage, const char *source);

#endif
