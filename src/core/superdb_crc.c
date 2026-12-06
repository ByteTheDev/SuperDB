/* superdb_crc — implementation. See superdb_crc.h.
 * Slice-by-8 CRC32 (IEEE): eight bytes per step, same digests as the
 * byte-at-a-time version it replaced. */
#include "superdb_crc.h"

static uint32_t sdb_crc_tab[8][256];
static volatile int sdb_crc_tab_ok = 0;

void sdb_crc_init(void) {
    uint32_t i, j, c;
    int t;
    if (sdb_crc_tab_ok) return;
    for (i = 0; i < 256; i++) {
        c = i;
        for (j = 0; j < 8; j++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        sdb_crc_tab[0][i] = c;
    }
    for (i = 0; i < 256; i++) {
        c = sdb_crc_tab[0][i];
        for (t = 1; t < 8; t++) {
            c = sdb_crc_tab[0][c & 0xFF] ^ (c >> 8);
            sdb_crc_tab[t][i] = c;
        }
    }
    sdb_crc_tab_ok = 1;
}

uint32_t sdb_crc_up(uint32_t s, const unsigned char *p, size_t n) {
    while (n >= 8) {
        uint32_t lo = s ^ ((uint32_t)p[0] | (uint32_t)p[1] << 8 |
                           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
        s = sdb_crc_tab[7][lo & 0xFF] ^ sdb_crc_tab[6][(lo >> 8) & 0xFF] ^
            sdb_crc_tab[5][(lo >> 16) & 0xFF] ^ sdb_crc_tab[4][lo >> 24] ^
            sdb_crc_tab[3][p[4]] ^ sdb_crc_tab[2][p[5]] ^
            sdb_crc_tab[1][p[6]] ^ sdb_crc_tab[0][p[7]];
        p += 8; n -= 8;
    }
    while (n--) s = sdb_crc_tab[0][(s ^ *p++) & 0xFF] ^ (s >> 8);
    return s;
}

uint32_t sdb_crc32(const unsigned char *p, size_t n) {
    sdb_crc_init();
    return sdb_crc_up(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}
