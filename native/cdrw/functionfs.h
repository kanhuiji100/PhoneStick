#ifndef PHONESTICK_CDRW_FUNCTIONFS_H
#define PHONESTICK_CDRW_FUNCTIONFS_H

/* Serve the already-loaded medium on a mounted FunctionFS instance. */
int functionfs_serve(const char *mountpoint, const char *ready_path);

#endif
