#include "gfdi.h"
#include <string.h>

static const uint16_t CRC_T[16] = {
    0x0000, 0xCC01, 0xD801, 0x1400, 0xF001, 0x3C00, 0x2800, 0xE401,
    0xA001, 0x6C00, 0x7800, 0xB401, 0x5000, 0x9C01, 0x8801, 0x4400 };

uint16_t gfdi_crc(uint16_t crc, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = d[i];
        crc = (((crc >> 4) & 4095) ^ CRC_T[crc & 15]) ^ CRC_T[b & 15];
        crc = (((crc >> 4) & 4095) ^ CRC_T[crc & 15]) ^ CRC_T[(b >> 4) & 15];
    }
    return crc;
}

size_t gfdi_cobs_encode(const uint8_t *data, size_t n, uint8_t *out)
{
    size_t o = 0, pos = 0;
    bool last_zero = false;
    out[o++] = 0;
    while (pos < n) {
        size_t start = pos, zero = pos;
        while (pos < n && data[pos++] != 0) zero++;
        last_zero = pos > zero;
        size_t psize = zero - start;
        while (psize >= 0xFE) {
            out[o++] = 0xFF;
            memcpy(out + o, data + start, 0xFE);
            o += 0xFE; psize -= 0xFE; start += 0xFE;
        }
        out[o++] = (uint8_t)(psize + 1);
        memcpy(out + o, data + start, psize);
        o += psize;
    }
    if (last_zero) out[o++] = 1;
    out[o++] = 0;
    return o;
}

/* decode one COBS block (without the delimiting zeros) */
static bool cobs_decode(const uint8_t *in, size_t n, uint8_t *out, size_t *olen)
{
    size_t i = 0, o = 0;
    while (i < n) {
        uint8_t code = in[i++];
        size_t psize = code - 1;
        if (code == 0 || i + psize > n) return false;
        memcpy(out + o, in + i, psize);
        o += psize; i += psize;
        if (code != 0xFF && i < n) out[o++] = 0;
    }
    *olen = o;
    return true;
}

void gfdi_decoder_init(gfdi_decoder_t *d, uint8_t *buf, uint8_t *dec, size_t cap, gfdi_frame_cb cb, void *ctx)
{
    d->buf = buf; d->dec = dec; d->cap = cap; d->len = 0; d->overflow = false; d->cb = cb; d->ctx = ctx;
}
void gfdi_decoder_reset(gfdi_decoder_t *d) { d->len = 0; d->overflow = false; }

void gfdi_decoder_feed(gfdi_decoder_t *d, const uint8_t *data, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = data[i];
        if (b != 0) {
            if (d->len < d->cap) d->buf[d->len++] = b; else d->overflow = true;
            continue;
        }
        /* delimiter */
        if (d->len > 0 && !d->overflow) {
            size_t olen;
            if (cobs_decode(d->buf, d->len, d->dec, &olen)) d->cb(d->dec, olen, d->ctx);
        }
        d->len = 0; d->overflow = false;
    }
}

void gfdi_msg_begin(gfdi_msg_t *m, uint8_t *buf, size_t cap, uint16_t type)
{
    m->buf = buf; m->cap = cap; m->len = 0;
    gfdi_put16(m, 0);
    gfdi_put16(m, type);
}
void gfdi_put8(gfdi_msg_t *m, uint8_t v) { if (m->len < m->cap) m->buf[m->len++] = v; }
void gfdi_put16(gfdi_msg_t *m, uint16_t v) { gfdi_put8(m, v & 0xff); gfdi_put8(m, v >> 8); }
void gfdi_put32(gfdi_msg_t *m, uint32_t v) { gfdi_put16(m, v & 0xffff); gfdi_put16(m, v >> 16); }
void gfdi_putbytes(gfdi_msg_t *m, const uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) gfdi_put8(m, b[i]); }
void gfdi_putstr(gfdi_msg_t *m, const char *s) { size_t n = strlen(s); if (n > 255) n = 255; gfdi_put8(m, n); gfdi_putbytes(m, (const uint8_t *)s, n); }

size_t gfdi_msg_finish(gfdi_msg_t *m)
{
    size_t total = m->len + 2;
    m->buf[0] = total & 0xff; m->buf[1] = total >> 8;
    uint16_t crc = gfdi_crc(0, m->buf, m->len);
    gfdi_put16(m, crc);
    return m->len;
}

int gfdi_parse(const uint8_t *f, size_t len, const uint8_t **payload, size_t *plen)
{
    if (len < 6) return -1;
    if (rd16(f) != len) return -1;
    if (gfdi_crc(0, f, len - 2) != rd16(f + len - 2)) return -1;
    int type = rd16(f + 2);
    if (type & 0x8000) type = (type & 0xff) + 5000;
    *payload = f + 4;
    *plen = len - 6;
    return type;
}
