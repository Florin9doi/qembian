/*
 * The BB5 modem's secure record storage (ISI resource 0x41), as the phone's Walletsecurestorage.dll uses it
 * (docs/research/rm1-secstore.md, H-rm1-secstore). Its clients are the Wallet and UNIPERTAR.EXE, the DRM rights
 * server, which keeps the key of its rights database here and does not start without it.
 *
 * A request is {resource 41, message, data}; the answer is message + 1. Numbers are big-endian. data[0] of an
 * answer is the status (00 OK, 05 not found, anything else an error) [V Ghidra 0x5033EB30].
 *   04 create {type, 0, blocks}                      -> 05 {st, 0, id32}
 *   06 read   {type, 0, id32}                        -> 07 {st, 0, id32, name block, body block}
 *   08 list   {type, 0, 1, category32 | FFFFFFFF} or {type, 1, count32, ids}
 *                    -> 09 {st, 0, fragments, this one (from 1), 0, type, count32, items}; the phone acknowledges a
 *                       fragment that is not the last with 1A {0 OK, 0}, then the next one is sent
 *   0A delete {type, 1, count32, ids}                -> 0B {st, 0}
 *   0C update {type, 0, id32, 0, 0, 0, blocks n, blocks} -> 0D {st, 0}
 * A name block is {01, 0, size16, category16, name bytes16, name}, a body block {02, 0, size16, body bytes32, body},
 * both padded to 4 bytes (size16 includes header and padding). A list item: {0, 0, 0, 0, id32, category16 [I],
 * name bytes16, 0 x4, name, padding}. The body is encrypted by the phone; it is kept as it came.
 * Everything else (the wallet code, PIN session: 00, 02, 0E, 10, 12, 14, 16, 18) gets the ISI common message
 * F0 {01, request}, which fails the client's request instead of leaving it waiting [V 0x50340944].
 *
 * Only glib here: tests/ngage_isi_test.c drives it through ngage_isi.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NGAGE_SECSTORE_H
#define NGAGE_SECSTORE_H

#define SECSTORE_MAGIC    "BB5SEC1\n"
#define SECSTORE_REPLY    4096          /* the largest answer, from data[0] on */
#define SECSTORE_FRAGMENT 1000          /* list items per answer, bytes; the phone's buffer is 0x7F8 [V] */
#define SECSTORE_OK       0x00
#define SECSTORE_ERROR    0x03
#define SECSTORE_NOTFOUND 0x05

typedef struct {
    uint32_t id;
    uint8_t type;
    GByteArray *block[2];               /* the name block and the body block, headers included */
} SecRecord;

typedef struct {
    GPtrArray *recs;
    uint32_t next_id;
    char *path;                         /* where it is kept; NULL = in memory only */
    GPtrArray *frags;                   /* the answers of a list still to be sent */
    uint8_t frag_tid;
} SecStore;

static uint32_t sec_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void sec_put32(GByteArray *a, uint32_t v)
{
    uint8_t b[4] = { v >> 24, v >> 16, v >> 8, v };

    g_byte_array_append(a, b, 4);
}

static void sec_rec_free(gpointer p)
{
    SecRecord *r = p;

    g_byte_array_unref(r->block[0]);
    g_byte_array_unref(r->block[1]);
    g_free(r);
}

static void sec_frag_free(gpointer p)
{
    g_byte_array_unref(p);
}

/* an empty block, for a record that was created without one: the phone wants both in a read */
static GByteArray *sec_block(unsigned kind)
{
    uint8_t b[8] = { kind + 1, 0, 0, 8 };

    return g_byte_array_append(g_byte_array_new(), b, 8);
}

static SecRecord *sec_rec_new(SecStore *s, uint32_t id, uint8_t type)
{
    SecRecord *r = g_new0(SecRecord, 1);

    r->id = id;
    r->type = type;
    r->block[0] = sec_block(0);
    r->block[1] = sec_block(1);
    g_ptr_array_add(s->recs, r);
    return r;
}

static void sec_init(SecStore *s)
{
    if (!s->recs) {
        s->recs = g_ptr_array_new_with_free_func(sec_rec_free);
        s->frags = g_ptr_array_new_with_free_func(sec_frag_free);
        s->next_id = 1;
    }
}

static SecRecord *sec_find(SecStore *s, uint8_t type, uint32_t id)
{
    for (unsigned i = 0; i < s->recs->len; i++) {
        SecRecord *r = g_ptr_array_index(s->recs, i);

        if (r->id == id && r->type == type) {
            return r;
        }
    }
    return NULL;
}

/* The blocks at p put into r (NULL: only checked); false = malformed. */
static bool sec_blocks(SecRecord *r, const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t size = n >= 8 ? p[2] << 8 | p[3] : 0;
        uint32_t used = 0;

        if (size < 8 || size > n || size > SECSTORE_REPLY / 2 - 8 || (p[0] != 1 && p[0] != 2)) {
            return false;
        }
        used = p[0] == 1 ? (uint32_t)(p[6] << 8 | p[7]) : sec_be32(p + 4);
        if (used > size - 8) {
            return false;
        }
        if (r) {
            GByteArray *a = r->block[p[0] - 1];
            static const uint8_t zero[4];

            g_byte_array_set_size(a, 0);
            g_byte_array_append(a, p, size);
            g_byte_array_append(a, zero, -size & 3);
        }
        size = MIN((size + 3) & ~3u, n);
        p += size;
        n -= size;
    }
    return true;
}

static bool sec_save(SecStore *s)
{
    g_autoptr(GByteArray) a = g_byte_array_new();

    if (!s->path) {
        return true;
    }
    g_byte_array_append(a, (const uint8_t *)SECSTORE_MAGIC, 8);
    sec_put32(a, s->next_id);
    sec_put32(a, s->recs->len);
    for (unsigned i = 0; i < s->recs->len; i++) {
        SecRecord *r = g_ptr_array_index(s->recs, i);

        sec_put32(a, r->id);
        sec_put32(a, r->type);
        sec_put32(a, r->block[0]->len + r->block[1]->len);
        g_byte_array_append(a, r->block[0]->data, r->block[0]->len);
        g_byte_array_append(a, r->block[1]->data, r->block[1]->len);
    }
    return g_file_set_contents(s->path, (const char *)a->data, a->len, NULL);
}

/*
 * The store is kept in path from now on (NULL: in memory). keep = take what the file holds; false = the phone's
 * flash is new, so an older phone's records go. false returned: the file is there but is not a store (left alone;
 * this run keeps its records in memory).
 */
static bool secstore_open(SecStore *s, const char *path, bool keep)
{
    g_autofree char *buf = NULL;
    gsize len = 0, at = 16;

    sec_init(s);
    g_ptr_array_set_size(s->recs, 0);
    g_ptr_array_set_size(s->frags, 0);
    s->next_id = 1;
    g_free(s->path);
    s->path = NULL;
    if (path && g_file_get_contents(path, &buf, &len, NULL)) {
        const uint8_t *b = (const uint8_t *)buf;

        if (len < 16 || memcmp(b, SECSTORE_MAGIC, 8)) {
            return false;
        }
        for (uint32_t i = 0; keep && i < sec_be32(b + 12); i++) {
            uint32_t n = at + 12 <= len ? sec_be32(b + at + 8) : 0;

            if (at + 12 > len || n > len - at - 12 || !sec_blocks(NULL, b + at + 12, n)) {
                g_ptr_array_set_size(s->recs, 0);
                return false;
            }
            sec_blocks(sec_rec_new(s, sec_be32(b + at), sec_be32(b + at + 4)), b + at + 12, n);
            at += 12 + n;
        }
        s->next_id = keep ? sec_be32(b + 8) : 1;
    }
    s->path = g_strdup(path);
    return keep || !len || sec_save(s);
}

static bool sec_listed(const SecRecord *r, const uint8_t *d, uint32_t n)
{
    uint32_t count = sec_be32(d + 2);

    if (r->type != d[0]) {
        return false;
    }
    if (!d[1]) {                        /* one category, or all */
        uint32_t cat = n >= 10 ? sec_be32(d + 6) : UINT32_MAX;

        return cat == UINT32_MAX || (cat & 0xffff) == (uint32_t)(r->block[0]->data[4] << 8 | r->block[0]->data[5]);
    }
    for (uint32_t i = 0; i < count && 10 + 4 * i <= n; i++) {
        if (sec_be32(d + 6 + 4 * i) == r->id) {
            return true;
        }
    }
    return false;
}

static void sec_list(SecStore *s, const uint8_t *d, uint32_t n)
{
    GByteArray *f = NULL;
    uint32_t count = 0;

    g_ptr_array_set_size(s->frags, 0);
    for (unsigned i = 0; i <= s->recs->len; i++) {
        SecRecord *r = i < s->recs->len ? g_ptr_array_index(s->recs, i) : NULL;
        const uint8_t *nb = r ? r->block[0]->data : NULL;
        uint32_t nlen = r ? r->block[0]->len - 8 : 0;

        if (r && !sec_listed(r, d, n)) {
            continue;
        }
        if (!f || (r && count && f->len + 16 + nlen > SECSTORE_FRAGMENT)) {
            uint8_t head[10] = { SECSTORE_OK, 0, 0, s->frags->len + 1, 0, d[0] };

            f = g_byte_array_append(g_byte_array_new(), head, sizeof(head));
            g_ptr_array_add(s->frags, f);
            count = 0;
        }
        if (r) {
            uint8_t item[16] = { 0, 0, 0, 0, r->id >> 24, r->id >> 16, r->id >> 8, r->id, nb[4], nb[5], nb[6], nb[7] };

            g_byte_array_append(f, item, sizeof(item));
            g_byte_array_append(f, nb + 8, nlen);
            count++;
            f->data[8] = count >> 8;
            f->data[9] = count;
        }
    }
    for (unsigned i = 0; i < s->frags->len; i++) {
        ((GByteArray *)g_ptr_array_index(s->frags, i))->data[2] = s->frags->len;
    }
}

/* the next fragment of a list into out; its length */
static uint32_t sec_fragment(SecStore *s, uint8_t *out)
{
    GByteArray *f = g_ptr_array_index(s->frags, 0);
    uint32_t n = MIN(f->len, SECSTORE_REPLY);

    memcpy(out, f->data, n);
    g_ptr_array_remove_index(s->frags, 0);
    return n;
}

/*
 * One request: transaction tid, message msg, data d. The answer's message goes to *resp, its data to out
 * (SECSTORE_REPLY bytes). Returns the data's length; 0 = nothing to send.
 */
static uint32_t secstore_request(SecStore *s, uint8_t tid, uint8_t msg, const uint8_t *d, uint32_t n, uint8_t *resp,
                                 uint8_t *out)
{
    SecRecord *r;
    uint32_t len = 2;

    sec_init(s);
    *resp = msg + 1;
    out[0] = SECSTORE_ERROR;
    out[1] = 0;
    switch (msg) {
    case 0x04:
        if (n < 2 || !sec_blocks(NULL, d + 2, n - 2)) {
            break;
        }
        r = sec_rec_new(s, s->next_id++, d[0]);
        sec_blocks(r, d + 2, n - 2);
        out[0] = sec_save(s) ? SECSTORE_OK : SECSTORE_ERROR;
        out[2] = r->id >> 24;
        out[3] = r->id >> 16;
        out[4] = r->id >> 8;
        out[5] = r->id;
        len = 6;
        break;
    case 0x06:
        r = n >= 6 ? sec_find(s, d[0], sec_be32(d + 2)) : NULL;
        out[0] = r ? SECSTORE_OK : SECSTORE_NOTFOUND;
        if (r) {
            memcpy(out + 2, d + 2, 4);
            memcpy(out + 6, r->block[0]->data, r->block[0]->len);
            memcpy(out + 6 + r->block[0]->len, r->block[1]->data, r->block[1]->len);
            len = 6 + r->block[0]->len + r->block[1]->len;
        }
        break;
    case 0x08:
        if (n >= 6) {
            sec_list(s, d, n);
            s->frag_tid = tid;
            len = sec_fragment(s, out);
        }
        break;
    case 0x1a:                          /* the phone's acknowledgement: 0 = go on */
        if (s->frags->len && tid == s->frag_tid && n) {
            if (!d[0]) {
                *resp = 0x09;
                return sec_fragment(s, out);
            }
            g_ptr_array_set_size(s->frags, 0);
        }
        return 0;
    case 0x0a:
        if (n >= 6) {
            out[0] = SECSTORE_NOTFOUND;
            for (uint32_t i = 0; i < sec_be32(d + 2) && 10 + 4 * i <= n; i++) {
                r = sec_find(s, d[0], sec_be32(d + 6 + 4 * i));
                if (r) {
                    g_ptr_array_remove(s->recs, r);
                    out[0] = SECSTORE_OK;
                }
            }
            if (out[0] == SECSTORE_OK && !sec_save(s)) {
                out[0] = SECSTORE_ERROR;
            }
        }
        break;
    case 0x0c:
        r = n >= 10 ? sec_find(s, d[0], sec_be32(d + 2)) : NULL;
        if (!r) {
            out[0] = SECSTORE_NOTFOUND;
        } else if (sec_blocks(NULL, d + 10, n - 10)) {
            sec_blocks(r, d + 10, n - 10);
            out[0] = sec_save(s) ? SECSTORE_OK : SECSTORE_ERROR;
        }
        break;
    default:
        *resp = 0xf0;
        out[0] = 0x01;
        out[1] = msg;
        break;
    }
    return len;
}

#endif
