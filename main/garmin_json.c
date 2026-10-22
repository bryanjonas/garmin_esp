#include "garmin_json.h"
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

#define T_NULL 0x00
#define T_SINT32 0x01
#define T_FLOAT 0x02
#define T_STRING 0x03
#define T_ARRAY 0x05
#define T_BOOL 0x09
#define T_MAP 0x0b
#define T_SINT64 0x0e
#define T_DOUBLE 0x0f

/* ---------------------------------------------------------------- growable buffer */
typedef struct { uint8_t *d; size_t n, cap; bool oom; } buf_t;
static void bput(buf_t *b, const void *p, size_t n)
{
    if (b->oom) return;
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256; while (nc < b->n + n) nc *= 2;
        uint8_t *x = realloc(b->d, nc); if (!x) { b->oom = true; return; }
        b->d = x; b->cap = nc;
    }
    memcpy(b->d + b->n, p, n); b->n += n;
}
static void b8(buf_t *b, uint8_t v) { bput(b, &v, 1); }
static void b32(buf_t *b, uint32_t v) { uint8_t x[4] = { v >> 24, v >> 16, v >> 8, v }; bput(b, x, 4); }
static void b64(buf_t *b, uint64_t v) { b32(b, v >> 32); b32(b, (uint32_t)v); }

/* ---------------------------------------------------------------- string table */
typedef struct { const char *s; uint32_t off; } str_t;
typedef struct { str_t *v; int n, cap; uint32_t next; bool oom; } strtab_t;
static void st_add(strtab_t *t, const char *s)
{
    for (int i = 0; i < t->n; i++) if (!strcmp(t->v[i].s, s)) return;
    if (t->n == t->cap) { int nc = t->cap ? t->cap * 2 : 16; str_t *x = realloc(t->v, nc * sizeof *x); if (!x) { t->oom = true; return; } t->v = x; t->cap = nc; }
    t->v[t->n].s = s; t->v[t->n].off = t->next; t->n++;
    t->next += 2 + strlen(s) + 1;
}
static int32_t st_off(const strtab_t *t, const char *s) { for (int i = 0; i < t->n; i++) if (!strcmp(t->v[i].s, s)) return t->v[i].off; return -1; }

/* breadth-first queue of cJSON nodes (also used for decode) */
typedef struct { const cJSON **v; int head, tail, cap; bool oom; } q_t;
static void q_push(q_t *q, const cJSON *c)
{
    if (q->tail == q->cap) { int nc = q->cap ? q->cap * 2 : 32; const cJSON **x = realloc(q->v, nc * sizeof *x); if (!x) { q->oom = true; return; } q->v = x; q->cap = nc; }
    q->v[q->tail++] = c;
}

static void collect_strings(const cJSON *root, strtab_t *t)
{
    q_t q = { 0 }; q_push(&q, root);
    while (q.head < q.tail && !q.oom && !t->oom) {
        const cJSON *o = q.v[q.head++];
        if (cJSON_IsObject(o)) {
            for (const cJSON *c = o->child; c; c = c->next) {
                st_add(t, c->string);
                if (cJSON_IsString(c)) st_add(t, c->valuestring);
                else if (cJSON_IsObject(c) || cJSON_IsArray(c)) q_push(&q, c);
            }
        } else if (cJSON_IsArray(o)) {
            for (const cJSON *c = o->child; c; c = c->next) {
                if (cJSON_IsString(c)) st_add(t, c->valuestring);
                else if (cJSON_IsObject(c) || cJSON_IsArray(c)) q_push(&q, c);
            }
        } else if (cJSON_IsString(o)) st_add(t, o->valuestring);
    }
    free(q.v);
}

/* data section is breadth first; map keys are queued as their own string items just before the value */
typedef struct { const cJSON *node; const char *key; } item_t;
typedef struct { item_t *v; int head, tail, cap; bool oom; } iq_t;
static void iq_push(iq_t *q, const cJSON *n, const char *k)
{
    if (q->tail == q->cap) { int nc = q->cap ? q->cap * 2 : 32; item_t *x = realloc(q->v, nc * sizeof *x); if (!x) { q->oom = true; return; } q->v = x; q->cap = nc; }
    q->v[q->tail].node = n; q->v[q->tail].key = k; q->tail++;
}

static void put_value(buf_t *out, const cJSON *n, const strtab_t *t)
{
    if (cJSON_IsNull(n) || !n) b8(out, T_NULL);
    else if (cJSON_IsBool(n)) { b8(out, T_BOOL); b8(out, cJSON_IsTrue(n)); }
    else if (cJSON_IsNumber(n)) {
        double d = n->valuedouble;
        if (d == floor(d) && fabs(d) < 9.2e18) {
            long long l = (long long)d;
            if (l >= INT32_MIN && l <= INT32_MAX) { b8(out, T_SINT32); b32(out, (uint32_t)(int32_t)l); }
            else { b8(out, T_SINT64); b64(out, (uint64_t)l); }
        } else if ((double)(float)d == d) { float f = (float)d; uint32_t u; memcpy(&u, &f, 4); b8(out, T_FLOAT); b32(out, u); }
        else { uint64_t u; memcpy(&u, &d, 8); b8(out, T_DOUBLE); b64(out, u); }
    } else if (cJSON_IsString(n)) { b8(out, T_STRING); b32(out, st_off(t, n->valuestring)); }
    else if (cJSON_IsArray(n)) { b8(out, T_ARRAY); b32(out, cJSON_GetArraySize(n)); }
    else if (cJSON_IsObject(n)) { b8(out, T_MAP); b32(out, cJSON_GetArraySize(n)); }
    else b8(out, T_NULL);
}

uint8_t *garmin_json_encode(const cJSON *root, size_t *out_len)
{
    strtab_t t = { 0 }; collect_strings(root, &t);
    buf_t strs = { 0 }, data = { 0 }, out = { 0 };
    for (int i = 0; i < t.n; i++) {
        size_t l = strlen(t.v[i].s) + 1;
        uint8_t h[2] = { l >> 8, l }; bput(&strs, h, 2); bput(&strs, t.v[i].s, l);   /* includes NUL */
    }
    iq_t q = { 0 }; iq_push(&q, root, NULL);
    while (q.head < q.tail && !q.oom) {
        item_t it = q.v[q.head++];
        if (it.key) { b8(&data, T_STRING); b32(&data, st_off(&t, it.key)); continue; }
        put_value(&data, it.node, &t);
        if (cJSON_IsArray(it.node)) for (const cJSON *c = it.node->child; c; c = c->next) iq_push(&q, c, NULL);
        else if (cJSON_IsObject(it.node)) for (const cJSON *c = it.node->child; c; c = c->next) { iq_push(&q, NULL, c->string); iq_push(&q, c, NULL); }
    }
    if (strs.n) { static const uint8_t m[4] = { 0xab, 0xcd, 0xab, 0xcd }; bput(&out, m, 4); b32(&out, strs.n); bput(&out, strs.d, strs.n); }
    { static const uint8_t m[4] = { 0xda, 0x7a, 0xda, 0x7a }; bput(&out, m, 4); b32(&out, data.n); bput(&out, data.d, data.n); }
    bool oom = out.oom || strs.oom || data.oom || q.oom || t.oom;
    free(strs.d); free(data.d); free(q.v); free(t.v);
    if (oom) { free(out.d); return NULL; }
    *out_len = out.n;
    return out.d;
}

/* ---------------------------------------------------------------- decode */
typedef struct { const uint8_t *p, *end; bool bad; } rd_t;
static uint32_t r32(rd_t *r) { if (r->p + 4 > r->end) { r->bad = true; return 0; } uint32_t v = (r->p[0] << 24) | (r->p[1] << 16) | (r->p[2] << 8) | r->p[3]; r->p += 4; return v; }
static uint64_t r64(rd_t *r) { uint64_t h = r32(r); return (h << 32) | r32(r); }
static int r8(rd_t *r) { if (r->p >= r->end) { r->bad = true; return 0; } return *r->p++; }

typedef struct { cJSON *node; uint32_t count; } pend_t;
typedef struct { pend_t *v; int head, tail, cap; bool oom; } pq_t;
static void pq_push(pq_t *q, cJSON *n, uint32_t c)
{
    if (q->tail == q->cap) { int nc = q->cap ? q->cap * 2 : 16; pend_t *x = realloc(q->v, nc * sizeof *x); if (!x) { q->oom = true; return; } q->v = x; q->cap = nc; }
    q->v[q->tail].node = n; q->v[q->tail].count = c; q->tail++;
}

static const char *str_at(const uint8_t *tab, size_t tlen, uint32_t off)
{
    if (off + 2 > tlen) return NULL;
    uint32_t l = (tab[off] << 8) | tab[off + 1];
    if (l == 0 || off + 2 + l > tlen || tab[off + 1 + l] != 0) return NULL;
    return (const char *)(tab + off + 2);
}

/* decode one value; containers are created empty and queued */
static cJSON *dec_value(rd_t *r, const uint8_t *tab, size_t tlen, pq_t *q)
{
    int type = r8(r);
    if (r->bad) return NULL;
    switch (type) {
    case T_NULL: return cJSON_CreateNull();
    case T_BOOL: return cJSON_CreateBool(r8(r) != 0);
    case T_SINT32: return cJSON_CreateNumber((int32_t)r32(r));
    case T_SINT64: return cJSON_CreateNumber((double)(int64_t)r64(r));
    case T_FLOAT: { uint32_t u = r32(r); float f; memcpy(&f, &u, 4); return cJSON_CreateNumber(f); }
    case T_DOUBLE: { uint64_t u = r64(r); double d; memcpy(&d, &u, 8); return cJSON_CreateNumber(d); }
    case T_STRING: { const char *s = str_at(tab, tlen, r32(r)); return s ? cJSON_CreateString(s) : NULL; }
    case T_ARRAY: { cJSON *a = cJSON_CreateArray(); pq_push(q, a, r32(r)); return a; }
    case T_MAP: { cJSON *o = cJSON_CreateObject(); pq_push(q, o, r32(r)); return o; }
    default: r->bad = true; return NULL;
    }
}

cJSON *garmin_json_decode(const uint8_t *buf, size_t len)
{
    if (len < 9) return NULL;
    rd_t r = { buf, buf + len, false };
    const uint8_t *tab = NULL; size_t tlen = 0;
    static const uint8_t SM[4] = { 0xab, 0xcd, 0xab, 0xcd }, DM[4] = { 0xda, 0x7a, 0xda, 0x7a };
    if (!memcmp(r.p, SM, 4)) {
        r.p += 4; tlen = r32(&r);
        if (r.bad || r.p + tlen > r.end) return NULL;
        tab = r.p; r.p += tlen;
    }
    if (r.p + 8 > r.end || memcmp(r.p, DM, 4)) return NULL;
    r.p += 4; uint32_t dlen = r32(&r);
    if (r.p + dlen > r.end) return NULL;
    r.end = r.p + dlen;
    pq_t q = { 0 };
    cJSON *root = dec_value(&r, tab, tlen, &q);
    while (root && !r.bad && q.head < q.tail && !q.oom) {
        pend_t pe = q.v[q.head++];
        for (uint32_t i = 0; i < pe.count && !r.bad; i++) {
            if (cJSON_IsObject(pe.node)) {
                cJSON *k = dec_value(&r, tab, tlen, &q);
                cJSON *v = dec_value(&r, tab, tlen, &q);
                if (!k || !v || !cJSON_IsString(k)) { cJSON_Delete(k); cJSON_Delete(v); r.bad = true; break; }
                cJSON_AddItemToObject(pe.node, k->valuestring, v);
                cJSON_Delete(k);
            } else {
                cJSON *v = dec_value(&r, tab, tlen, &q);
                if (!v) { r.bad = true; break; }
                cJSON_AddItemToArray(pe.node, v);
            }
        }
    }
    free(q.v);
    if (r.bad || q.oom) { cJSON_Delete(root); return NULL; }
    return root;
}
