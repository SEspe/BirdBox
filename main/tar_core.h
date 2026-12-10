#pragma once
/* Streaming tar (USTAR) headers for the SD backup downloads (FSD §7).
 * Pure C, no ESP-IDF headers, unit-tested in test/host.
 *
 * Captures are already compressed JPEGs, so the archive is plain tar: no zip
 * library, no compression pass, and no size limit beyond the 8 GB a USTAR size
 * field can state. The HTTP handler writes one header, then the file's bytes,
 * then padding, file by file, so nothing is ever buffered whole. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TAR_BLOCK 512u

/* Fills hdr with a USTAR header for a regular file called name (an archive
 * path such as "captures/2026-12-06/183501.jpg") of the given size and mtime.
 * Names up to 100 characters go in the name field; longer ones are split at a
 * '/' into prefix (<= 155) and name (<= 100). Returns 0, or -1 when the name
 * cannot be represented or the size exceeds the 11-digit octal field. */
int tar_header(uint8_t hdr[TAR_BLOCK], const char *name, uint64_t size, uint64_t mtime);

/* Zero bytes that follow a file of this size to reach the next 512-byte block. */
size_t tar_pad(uint64_t size);

/* True when s is exactly YYYY-MM-DD (digits and dashes, nothing else). The
 * backup endpoint builds a path from this string, so it must not admit "..",
 * slashes or anything longer than a day folder name. */
bool tar_day_ok(const char *s);
