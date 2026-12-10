#include "tar_core.h"

#include <string.h>

/* Octal field of width digits + NUL, zero padded on the left. */
static void put_octal(uint8_t *dst, size_t width, uint64_t v)
{
    dst[width - 1] = 0;
    for (size_t i = width - 1; i-- > 0;) {
        dst[i] = (uint8_t) ('0' + (v & 7u));
        v >>= 3;
    }
}

static void put_str(uint8_t *dst, size_t width, const char *s)
{
    size_t n = strlen(s);
    if (n > width) n = width;
    memcpy(dst, s, n);
}

int tar_header(uint8_t hdr[TAR_BLOCK], const char *name, uint64_t size, uint64_t mtime)
{
    if (!name || size >= (1ull << 33)) return -1;   /* 11 octal digits: < 8 GB */

    size_t len = strlen(name);
    if (len == 0) return -1;

    memset(hdr, 0, TAR_BLOCK);
    if (len <= 100) {
        put_str(hdr + 0, 100, name);                 /* name, no prefix */
    } else {
        /* Split at the last '/' that leaves a name of at most 100 characters
         * and a prefix of at most 155. */
        size_t cut = 0;
        for (size_t i = 0; i < len; i++) {
            if (name[i] != '/') continue;
            size_t plen = i, nlen = len - i - 1;
            if (plen <= 155 && nlen >= 1 && nlen <= 100) cut = i;
        }
        if (cut == 0) return -1;
        memcpy(hdr + 345, name, cut);                /* prefix: before the cut */
        put_str(hdr + 0, 100, name + cut + 1);       /* name: after the cut */
    }

    put_octal(hdr + 100, 8, 0644);                   /* mode  */
    put_octal(hdr + 108, 8, 0);                      /* uid   */
    put_octal(hdr + 116, 8, 0);                      /* gid   */
    put_octal(hdr + 124, 12, size);                  /* size  */
    put_octal(hdr + 136, 12, mtime);                 /* mtime */
    memset(hdr + 148, ' ', 8);                       /* checksum placeholder */
    hdr[156] = '0';                                  /* regular file */
    memcpy(hdr + 257, "ustar", 6);                   /* magic incl. NUL */
    memcpy(hdr + 263, "00", 2);                      /* version */

    /* Checksum: sum of all 512 bytes with the checksum field read as spaces.
     * Stored as six octal digits, a NUL, then a space. */
    unsigned sum = 0;
    for (size_t i = 0; i < TAR_BLOCK; i++) sum += hdr[i];
    for (int i = 5; i >= 0; i--) {
        hdr[148 + i] = (uint8_t) ('0' + (sum & 7u));
        sum >>= 3;
    }
    hdr[154] = 0;
    hdr[155] = ' ';
    return 0;
}

size_t tar_pad(uint64_t size)
{
    size_t r = (size_t) (size % TAR_BLOCK);
    return r ? TAR_BLOCK - r : 0;
}

bool tar_day_ok(const char *s)
{
    if (!s || strlen(s) != 10) return false;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            if (s[i] != '-') return false;
        } else if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}
