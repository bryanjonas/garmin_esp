#include "../main/gfdi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int got; static uint8_t last[4096]; static size_t lastn;
static void cb(const uint8_t *f, size_t n, void *c) { got++; memcpy(last, f, n); lastn = n; }
int main(int argc, char **argv)
{
    /* mode "vec": print crc and cobs for stdin hex, for cross-checking with the python port */
    if (argc > 1 && !strcmp(argv[1], "vec")) {
        char line[9000];
        while (fgets(line, sizeof line, stdin)) {
            uint8_t d[4000]; size_t n = 0;
            for (char *p = line; p[0] && p[1] && p[0] != '\n'; p += 2) { unsigned v; sscanf(p, "%2x", &v); d[n++] = v; }
            static uint8_t o[9000];
            size_t on = gfdi_cobs_encode(d, n, o);
            printf("%04x ", gfdi_crc(0, d, n));
            for (size_t i = 0; i < on; i++) printf("%02x", o[i]);
            printf("\n");
        }
        return 0;
    }
    /* roundtrip with random data incl. zeros, fragmented feed */
    srand(1);
    static uint8_t buf[4096], dec[4096], enc[9000];
    gfdi_decoder_t d; gfdi_decoder_init(&d, buf, dec, 4096, cb, NULL);
    for (int t = 0; t < 2000; t++) {
        uint8_t msg[1500]; size_t n = 1 + rand() % 1400;
        for (size_t i = 0; i < n; i++) msg[i] = (rand() % 4 == 0) ? 0 : (rand() & 0xff);
        if (t % 7 == 0) msg[n - 1] = 0;
        size_t en = gfdi_cobs_encode(msg, n, enc);
        got = 0;
        for (size_t i = 0; i < en;) { size_t c = 1 + rand() % 40; if (i + c > en) c = en - i; gfdi_decoder_feed(&d, enc + i, c); i += c; }
        if (got != 1 || lastn != n || memcmp(last, msg, n)) { printf("FAIL t=%d n=%zu got=%d lastn=%zu\n", t, n, got, lastn); return 1; }
    }
    /* frame build/parse */
    uint8_t fb[64]; gfdi_msg_t m; gfdi_msg_begin(&m, fb, 64, 5050); gfdi_put8(&m, 3); size_t fl = gfdi_msg_finish(&m);
    const uint8_t *p; size_t pl; int ty = gfdi_parse(fb, fl, &p, &pl);
    if (ty != 5050 || pl != 1 || p[0] != 3) { puts("FAIL frame"); return 1; }
    puts("OK"); return 0;
}
