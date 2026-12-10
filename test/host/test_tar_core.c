#include "test.h"
#include "tar_core.h"

#include <stdlib.h>

/* Reads an octal field back, the way tar does. */
static unsigned long long read_octal(const uint8_t *f, size_t width)
{
    unsigned long long v = 0;
    for (size_t i = 0; i < width; i++) {
        if (f[i] < '0' || f[i] > '7') break;
        v = v * 8 + (f[i] - '0');
    }
    return v;
}

/* Recomputes the checksum with the field read as spaces, as tar does. */
static int checksum_ok(const uint8_t hdr[TAR_BLOCK])
{
    unsigned sum = 0;
    for (size_t i = 0; i < TAR_BLOCK; i++)
        sum += (i >= 148 && i < 156) ? ' ' : hdr[i];
    return read_octal(hdr + 148, 8) == sum;
}

void test_tar_core(void)
{
    uint8_t hdr[TAR_BLOCK];

    /* A short name: no prefix, size and mtime in octal, valid checksum. */
    CHECK_INT(tar_header(hdr, "captures/2026-12-06/183501.jpg", 10, 1700000000u), 0);
    CHECK_STR((const char *) hdr, "captures/2026-12-06/183501.jpg");
    CHECK_INT(hdr[345], 0);                          /* prefix empty */
    CHECK_INT(read_octal(hdr + 124, 12), 10);        /* size */
    CHECK_INT(read_octal(hdr + 136, 12), 1700000000u);
    CHECK_INT(hdr[156], '0');                        /* regular file */
    CHECK(memcmp(hdr + 257, "ustar\0" "00", 8) == 0);
    CHECK(checksum_ok(hdr));

    /* A name longer than 100 characters splits at a '/' into prefix and name. */
    char longname[160];
    memset(longname, 'a', sizeof(longname));
    longname[59] = '/';                              /* prefix = first 59 chars */
    longname[150] = '\0';
    CHECK_INT(tar_header(hdr, longname, 1, 0), 0);
    CHECK(memcmp(hdr + 345, longname, 59) == 0);
    CHECK_INT(hdr[345 + 59], 0);
    CHECK(memcmp(hdr, longname + 60, 90) == 0);      /* name = rest, 90 chars */
    CHECK(checksum_ok(hdr));

    /* Too long to split (no '/' within the limits) is refused. */
    char noslash[300];
    memset(noslash, 'b', sizeof(noslash) - 1);
    noslash[sizeof(noslash) - 1] = '\0';
    CHECK_INT(tar_header(hdr, noslash, 1, 0), -1);

    /* A size beyond the octal field is refused; the largest allowed is accepted. */
    CHECK_INT(tar_header(hdr, "x", 1ull << 33, 0), -1);
    CHECK_INT(tar_header(hdr, "x", (1ull << 33) - 1, 0), 0);
    CHECK_INT(tar_header(hdr, NULL, 1, 0), -1);
    CHECK_INT(tar_header(hdr, "", 1, 0), -1);

    /* Padding brings every file to a 512-byte boundary. */
    CHECK_INT(tar_pad(0), 0);
    CHECK_INT(tar_pad(1), 511);
    CHECK_INT(tar_pad(511), 1);
    CHECK_INT(tar_pad(512), 0);
    CHECK_INT(tar_pad(513), 511);

    /* Day folder names: exactly YYYY-MM-DD, nothing that could escape the folder. */
    CHECK(tar_day_ok("2026-12-06"));
    CHECK(!tar_day_ok("2026-12-6"));
    CHECK(!tar_day_ok("2026-12-06/"));
    CHECK(!tar_day_ok("../etc/pw"));
    CHECK(!tar_day_ok("2026/12/06"));
    CHECK(!tar_day_ok("2026-12-06x"));
    CHECK(!tar_day_ok("20a6-12-06"));
    CHECK(!tar_day_ok(NULL));
}
