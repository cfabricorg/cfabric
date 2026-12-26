#ifndef CFPKG_ARCHIVE_H
#define CFPKG_ARCHIVE_H

#include <stddef.h>

/* Safely extract a Cargo .crate archive (gzip-compressed tar) into dest_root.
 *
 * All archive entries must live under the single top-level directory named by
 * top_dir (usually "<package>-<version>"); that prefix is stripped before the
 * files are written into dest_root. Only regular files and directories are
 * accepted: path traversal, absolute paths, symlinks, hard links and device
 * entries are rejected. The gzip CRC32/size trailer and tar checksums are
 * verified.
 *
 * Returns 0 on success, or -1 with a diagnostic in error. */
int cfpkg_extract_crate_archive(const char *archive_path, const char *top_dir,
                                const char *dest_root, char *error,
                                size_t error_size);

#endif
