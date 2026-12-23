/*
 * Entry codec; see codec.h and fileformat.md §3.
 */
#include "codec.h"

#include <stdlib.h>
#include <string.h>

#include "qcbor/qcbor_decode.h"
#include "qcbor/qcbor_encode.h"

int codec_utf8(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t len;
        uint32_t cp, min;
        if ((c & 0xE0u) == 0xC0u) {
            len = 2, cp = c & 0x1Fu, min = 0x80;
        } else if ((c & 0xF0u) == 0xE0u) {
            len = 3, cp = c & 0x0Fu, min = 0x800;
        } else if ((c & 0xF8u) == 0xF0u) {
            len = 4, cp = c & 0x07u, min = 0x10000;
        } else {
            return 0;
        }
        if (n - i < len)
            return 0;
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xC0u) != 0x80u)
                return 0;
            cp = (cp << 6u) | (s[i + k] & 0x3Fu);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return 0;
        i += len;
    }
    return 1;
}

static uint64_t bits(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

int codec_same(const codec_value *a, const codec_value *b) {
    if (a->type != b->type)
        return 0;
    switch (a->type) {
    case CV_INT:
        return a->i == b->i;
    case CV_REAL:
        return bits(a->d) == bits(b->d); /* exact: 0.0 and -0.0 differ */
    case CV_TEXT:
    case CV_BLOB:
        return a->n == b->n && (a->n == 0 || memcmp(a->p, b->p, a->n) == 0);
    default:
        return 1;
    }
}

static UsefulBufC ubc(const uint8_t *p, size_t n) {
    return (UsefulBufC){p ? p : (const uint8_t *)"", n};
}

static void add_text(QCBOREncodeContext *e, const uint8_t *p, size_t n) {
    if (codec_utf8(p, n)) {
        QCBOREncode_AddText(e, ubc(p, n));
    } else {
        QCBOREncode_AddTag(e, CODEC_TAG_BYTES_TEXT);
        QCBOREncode_AddBytes(e, ubc(p, n));
    }
}

static void add_value(QCBOREncodeContext *e, const codec_value *v) {
    switch (v->type) {
    case CV_INT:
        QCBOREncode_AddInt64(e, v->i);
        break;
    case CV_REAL:
        QCBOREncode_AddDouble(e, v->d); /* shortest exact form: f16, f32 or f64 */
        break;
    case CV_TEXT:
        add_text(e, v->p, v->n);
        break;
    case CV_BLOB:
        QCBOREncode_AddBytes(e, ubc(v->p, v->n));
        break;
    default:
        QCBOREncode_AddNULL(e);
    }
}

/* Everything an encoder needs, so one emit function per shape can run twice: once to
 * measure, once to write. */
typedef struct {
    int type;
    int64_t tbl;
    const codec_value *key, *old_row, *new_row;
    size_t nkey, ncols;
    const uint8_t *commit;
    const uint8_t *mask; /* UPDATE: big-endian bitmap, leading zeros stripped */
    size_t mask_len;
    const char *name, *sql;
    const codec_schema_item *items; /* SCHEMA; sql holds the statement */
    size_t nitems;
    int64_t size;         /* REWIND: tbl holds target_seq, sql the reason */
    const uint8_t *peaks; /* REWIND */
    size_t npeaks;
    const codec_value *new_key;
} args;

typedef void (*emit_fn)(QCBOREncodeContext *, const args *);

static size_t encode(emit_fn f, const args *a, uint8_t *buf, size_t cap) {
    QCBOREncodeContext e;
    size_t n;
    QCBOREncode_Init(&e, SizeCalculateUsefulBuf);
    f(&e, a);
    if (QCBOREncode_FinishGetSize(&e, &n) != QCBOR_SUCCESS)
        return 0;
    if (!buf || n > cap)
        return n;
    QCBOREncode_Init(&e, (UsefulBuf){buf, cap});
    f(&e, a);
    return QCBOREncode_FinishGetSize(&e, &n) == QCBOR_SUCCESS ? n : 0;
}

static int changed(const args *a, size_t i) {
    return (int)(((unsigned)a->mask[a->mask_len - 1 - i / 8] >> (i % 8)) & 1u);
}

static void add_vals(QCBOREncodeContext *e, const args *a, const codec_value *row,
                     int only_changed) {
    QCBOREncode_OpenArray(e);
    for (size_t i = 0; i < a->ncols; i++)
        if (!only_changed || (i / 8 < a->mask_len && changed(a, i)))
            add_value(e, &row[i]);
    QCBOREncode_CloseArray(e);
}

static void emit_payload(QCBOREncodeContext *e, const args *a) {
    if (a->type == 2) {
        QCBOREncode_OpenArray(e);
        add_vals(e, a, a->old_row, 1);
        add_vals(e, a, a->new_row, 1);
        QCBOREncode_CloseArray(e);
    } else {
        add_vals(e, a, a->type == 1 ? a->new_row : a->old_row, 0);
    }
}

static void emit_key(QCBOREncodeContext *e, const args *a);

static void emit_row(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddUInt64(e, (uint64_t)a->type);
    QCBOREncode_AddInt64(e, a->tbl);
    emit_key(e, a);
    if (a->type == 2) {
        if (a->mask_len <= 8) {
            uint64_t m = 0;
            for (size_t i = 0; i < a->mask_len; i++)
                m = (m << 8u) | a->mask[i];
            QCBOREncode_AddUInt64(e, m);
        } else {
            QCBOREncode_AddPositiveBignum(e, ubc(a->mask, a->mask_len));
        }
    }
    if (a->commit)
        QCBOREncode_AddBytes(e, ubc(a->commit, 32));
    else
        emit_payload(e, a);
    if (a->new_key) {
        args key = *a;
        key.key = a->new_key;
        emit_key(e, &key);
    }
    QCBOREncode_CloseArray(e);
}

/* Fills a->mask for UPDATE. Returns 0 if nothing changed, -1 if out of memory. */
static int make_mask(args *a, uint8_t **owned) {
    *owned = NULL;
    if (a->type != 2)
        return 1;
    size_t nbytes = (a->ncols + 7) / 8;
    uint8_t *m = calloc(nbytes ? nbytes : 1, 1);
    if (!m)
        return -1;
    for (size_t i = 0; i < a->ncols; i++)
        if (!codec_same(&a->old_row[i], &a->new_row[i]))
            m[nbytes - 1 - i / 8] |= (uint8_t)(1u << (i % 8));
    size_t skip = 0;
    while (skip < nbytes && m[skip] == 0)
        skip++;
    *owned = m;
    a->mask = m + skip;
    a->mask_len = nbytes - skip;
    return a->mask_len != 0;
}

size_t codec_payload(int type, const codec_value *old_row, const codec_value *new_row, size_t ncols,
                     uint8_t *buf, size_t cap) {
    args a = {.type = type, .old_row = old_row, .new_row = new_row, .ncols = ncols};
    uint8_t *m;
    size_t n = make_mask(&a, &m) > 0 ? encode(emit_payload, &a, buf, cap) : 0;
    free(m);
    return n;
}

size_t codec_row_keys(int type, int64_t tbl, const codec_value *key, size_t nkey,
                      const codec_value *old_row, const codec_value *new_row, size_t ncols,
                      const uint8_t *commit, const codec_value *new_key, uint8_t *buf, size_t cap) {
    if (type < 1 || type > 3)
        return 0;
    args a = {.type = type,
              .tbl = tbl,
              .key = key,
              .nkey = nkey,
              .old_row = old_row,
              .new_row = new_row,
              .ncols = ncols,
              .commit = commit,
              .new_key = new_key};
    uint8_t *m;
    size_t n = make_mask(&a, &m) > 0 ? encode(emit_row, &a, buf, cap) : 0;
    free(m);
    return n;
}

size_t codec_row(int type, int64_t tbl, const codec_value *key, size_t nkey,
                 const codec_value *old_row, const codec_value *new_row, size_t ncols,
                 const uint8_t *commit, uint8_t *buf, size_t cap) {
    return codec_row_keys(type, tbl, key, nkey, old_row, new_row, ncols, commit, NULL, buf, cap);
}

static void emit_key(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    for (size_t i = 0; i < a->nkey; i++)
        add_value(e, &a->key[i]);
    QCBOREncode_CloseArray(e);
}

size_t codec_key(const codec_value *key, size_t nkey, uint8_t *buf, size_t cap) {
    args a = {.key = key, .nkey = nkey};
    return encode(emit_key, &a, buf, cap);
}

static void emit_track(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddUInt64(e, a->name ? 5 : 6);
    QCBOREncode_AddInt64(e, a->tbl);
    if (a->name) {
        add_text(e, (const uint8_t *)a->name, strlen(a->name));
        add_text(e, (const uint8_t *)a->sql, strlen(a->sql));
    }
    QCBOREncode_CloseArray(e);
}

size_t codec_track(int64_t tbl, const char *name, const char *create_sql, uint8_t *buf,
                   size_t cap) {
    args a = {.tbl = tbl, .name = name, .sql = create_sql};
    return name && create_sql ? encode(emit_track, &a, buf, cap) : 0;
}

size_t codec_untrack(int64_t tbl, uint8_t *buf, size_t cap) {
    args a = {.tbl = tbl};
    return encode(emit_track, &a, buf, cap);
}

static void add_text_or_null(QCBOREncodeContext *e, const char *s) {
    if (s)
        add_text(e, (const uint8_t *)s, strlen(s));
    else
        QCBOREncode_AddNULL(e);
}

static void emit_schema(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddUInt64(e, 4);
    add_text_or_null(e, a->sql);
    QCBOREncode_OpenArray(e);
    for (size_t i = 0; i < a->nitems; i++) {
        const codec_schema_item *it = &a->items[i];
        QCBOREncode_OpenArray(e);
        add_text_or_null(e, it->type);
        add_text_or_null(e, it->name);
        add_text_or_null(e, it->old_sql);
        add_text_or_null(e, it->new_sql);
        if (it->old_name)
            add_text_or_null(e, it->old_name);
        QCBOREncode_CloseArray(e);
    }
    QCBOREncode_CloseArray(e);
    QCBOREncode_CloseArray(e);
}

size_t codec_schema(const char *stmt, const codec_schema_item *items, size_t n, uint8_t *buf,
                    size_t cap) {
    args a = {.sql = stmt, .items = items, .nitems = n};
    return encode(emit_schema, &a, buf, cap);
}

static void emit_rewind(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddUInt64(e, 7);
    QCBOREncode_AddInt64(e, a->tbl);
    QCBOREncode_AddInt64(e, a->size);
    QCBOREncode_AddBytes(e, ubc(a->peaks, a->npeaks));
    add_text_or_null(e, a->sql);
    QCBOREncode_CloseArray(e);
}

size_t codec_rewind(int64_t target_seq, int64_t size, const uint8_t *peaks, size_t npeaks,
                    const char *reason, uint8_t *buf, size_t cap) {
    args a = {.tbl = target_seq, .size = size, .peaks = peaks, .npeaks = npeaks, .sql = reason};
    return encode(emit_rewind, &a, buf, cap);
}

static void emit_erase(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddUInt64(e, 9);
    QCBOREncode_AddInt64(e, a->tbl);
    emit_key(e, a);
    add_text_or_null(e, a->sql);
    QCBOREncode_CloseArray(e);
}

size_t codec_erase(int64_t tbl, const codec_value *key, size_t nkey, const char *reason,
                   uint8_t *buf, size_t cap) {
    args a = {.tbl = tbl, .key = key, .nkey = nkey, .sql = reason};
    return encode(emit_erase, &a, buf, cap);
}

static void emit_checkpoint(QCBOREncodeContext *e, const args *a) {
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddUInt64(e, 10);
    QCBOREncode_AddInt64(e, a->size);
    QCBOREncode_AddBytes(e, ubc(a->peaks, a->npeaks));
    QCBOREncode_AddBytes(e, ubc(a->commit, 32));
    QCBOREncode_CloseArray(e);
}

size_t codec_checkpoint(int64_t leaves, const uint8_t *peaks, size_t len, const uint8_t digest[32],
                        uint8_t *buf, size_t cap) {
    args a = {.size = leaves, .peaks = peaks, .npeaks = len, .commit = digest};
    return encode(emit_checkpoint, &a, buf, cap);
}

/* ---- Canonical check: decode, re-encode, compare ---- */

static int reencode(QCBORDecodeContext *d, QCBOREncodeContext *e) {
    QCBORItem it;
    int items = 0;
    for (;;) {
        QCBORError err = QCBORDecode_GetNext(d, &it);
        if (err == QCBOR_ERR_NO_MORE_ITEMS)
            return items > 0;
        if (err != QCBOR_SUCCESS)
            return 0;
        /* One top-level item, and it must be an array. */
        if (it.uNestingLevel == 0 && (items > 0 || it.uDataType != QCBOR_TYPE_ARRAY))
            return 0;
        items++;

        uint64_t tag = QCBORDecode_GetNthTag(d, &it, 0);
        if (tag != CBOR_TAG_INVALID64) {
            if (tag != CODEC_TAG_BYTES_TEXT || it.uDataType != QCBOR_TYPE_BYTE_STRING ||
                QCBORDecode_GetNthTag(d, &it, 1) != CBOR_TAG_INVALID64 ||
                codec_utf8(it.val.string.ptr, it.val.string.len))
                return 0;
            QCBOREncode_AddTag(e, tag);
        }
        int opened = 0;
        switch (it.uDataType) {
        case QCBOR_TYPE_ARRAY:
            if (it.val.uCount == QCBOR_COUNT_INDICATES_INDEFINITE_LENGTH)
                return 0;
            QCBOREncode_OpenArray(e);
            if (it.val.uCount == 0)
                QCBOREncode_CloseArray(e);
            opened = it.val.uCount > 0;
            break;
        case QCBOR_TYPE_INT64:
            QCBOREncode_AddInt64(e, it.val.int64);
            break;
        case QCBOR_TYPE_UINT64:
            QCBOREncode_AddUInt64(e, it.val.uint64);
            break;
        case QCBOR_TYPE_DOUBLE:
            QCBOREncode_AddDouble(e, it.val.dfnum);
            break;
        case QCBOR_TYPE_FLOAT:
            QCBOREncode_AddDouble(e, (double)it.val.fnum);
            break;
        case QCBOR_TYPE_TEXT_STRING:
            if (!codec_utf8(it.val.string.ptr, it.val.string.len))
                return 0;
            QCBOREncode_AddText(e, it.val.string);
            break;
        case QCBOR_TYPE_BYTE_STRING:
            QCBOREncode_AddBytes(e, it.val.string);
            break;
        case QCBOR_TYPE_POSBIGNUM: /* only above 2^64 - 1, no leading zero */
            if (it.val.bigNum.len < 9 || ((const uint8_t *)it.val.bigNum.ptr)[0] == 0)
                return 0;
            QCBOREncode_AddPositiveBignum(e, it.val.bigNum);
            break;
        case QCBOR_TYPE_TRUE:
        case QCBOR_TYPE_FALSE:
            QCBOREncode_AddBool(e, it.uDataType == QCBOR_TYPE_TRUE);
            break;
        case QCBOR_TYPE_NULL:
            QCBOREncode_AddNULL(e);
            break;
        default: /* maps, other simple values, other tags, ... */
            return 0;
        }
        for (int depth = it.uNestingLevel + opened; depth > it.uNextNestLevel; depth--)
            QCBOREncode_CloseArray(e);
    }
}

int codec_canonical(const uint8_t *e, size_t n) {
    if (!e || n == 0)
        return 0;
    uint8_t *out = malloc(n);
    if (!out)
        return 0;
    QCBORDecodeContext d;
    QCBOREncodeContext enc;
    UsefulBufC got;
    QCBORDecode_Init(&d, (UsefulBufC){e, n}, QCBOR_DECODE_MODE_NORMAL);
    QCBOREncode_Init(&enc, (UsefulBuf){out, n});
    int ok = reencode(&d, &enc) && QCBORDecode_Finish(&d) == QCBOR_SUCCESS &&
             QCBOREncode_Finish(&enc, &got) == QCBOR_SUCCESS && got.len == n &&
             memcmp(got.ptr, e, n) == 0;
    free(out);
    return ok;
}

size_t codec_items(const uint8_t *e, size_t n, codec_item *out, size_t cap) {
    if (!codec_canonical(e, n))
        return 0;
    QCBORDecodeContext d;
    QCBORItem it;
    size_t k = 0;
    QCBORDecode_Init(&d, (UsefulBufC){e, n}, QCBOR_DECODE_MODE_NORMAL);
    while (QCBORDecode_GetNext(&d, &it) == QCBOR_SUCCESS) {
        codec_item c = {.kind = CI_VALUE, .depth = it.uNestingLevel};
        switch (it.uDataType) {
        case QCBOR_TYPE_ARRAY:
            c.kind = CI_ARRAY;
            c.count = it.val.uCount;
            break;
        case QCBOR_TYPE_INT64:
            c.v.type = CV_INT;
            c.v.i = it.val.int64;
            break;
        case QCBOR_TYPE_UINT64:
            c.kind = CI_UINT;
            c.u = it.val.uint64;
            break;
        case QCBOR_TYPE_DOUBLE:
            c.v.type = CV_REAL;
            c.v.d = it.val.dfnum;
            break;
        case QCBOR_TYPE_FLOAT:
            c.v.type = CV_REAL;
            c.v.d = (double)it.val.fnum;
            break;
        case QCBOR_TYPE_TEXT_STRING:
            c.v.type = CV_TEXT;
            c.v.p = it.val.string.ptr;
            c.v.n = it.val.string.len;
            break;
        case QCBOR_TYPE_BYTE_STRING: /* tagged: TEXT that isn't UTF-8 */
            c.v.type =
                QCBORDecode_GetNthTag(&d, &it, 0) == CODEC_TAG_BYTES_TEXT ? CV_TEXT : CV_BLOB;
            c.v.p = it.val.string.ptr;
            c.v.n = it.val.string.len;
            break;
        case QCBOR_TYPE_POSBIGNUM:
            c.kind = CI_BIGNUM;
            c.v.p = it.val.bigNum.ptr;
            c.v.n = it.val.bigNum.len;
            break;
        case QCBOR_TYPE_TRUE:
        case QCBOR_TYPE_FALSE:
            c.kind = CI_BOOL;
            c.u = it.uDataType == QCBOR_TYPE_TRUE;
            break;
        default: /* NULL; codec_canonical allows nothing else */
            c.v.type = CV_NULL;
        }
        if (k < cap)
            out[k] = c;
        k++;
    }
    return k;
}

static size_t after_item(const codec_item *it, size_t n, size_t pos) {
    size_t end = pos + 1;
    while (end < n && it[end].depth > it[pos].depth)
        end++;
    return end;
}

size_t codec_field(const codec_item *it, size_t n, size_t field) {
    for (size_t pos = 1; pos < n; pos = after_item(it, n, pos))
        if (field-- == 0)
            return pos;
    return n;
}

static int value_type(const codec_item *it, int type) {
    return it->kind == CI_VALUE && it->v.type == type;
}

static int nonnegative(const codec_item *it) { return value_type(it, CV_INT) && it->v.i >= 0; }

static int text_or_null(const codec_item *it) {
    return value_type(it, CV_TEXT) || value_type(it, CV_NULL);
}

static int list_values(const codec_item *it, size_t n, size_t pos) {
    if (it[pos].kind != CI_ARRAY || it[pos].count >= n - pos)
        return 0;
    for (size_t k = 1; k <= it[pos].count; k++)
        if (it[pos + k].kind != CI_VALUE || it[pos + k].depth != it[pos].depth + 1)
            return 0;
    return 1;
}

int codec_key_items(const codec_item *it, size_t n, size_t pos) {
    if (pos >= n || !list_values(it, n, pos) || !it[pos].count)
        return 0;
    for (size_t i = 1; i <= it[pos].count; i++)
        if (value_type(it + pos + i, CV_NULL))
            return 0;
    return 1;
}

static int init_fields(const codec_item *it, size_t n, size_t pos) {
    const char *options[] = {"erasable", "row_index"};
    if (it[pos].kind != CI_ARRAY || it[pos].count != 2 || n - pos - 1 < 6)
        return 0;
    pos++;
    for (size_t k = 0; k < 2; k++, pos += 3) {
        size_t len = strlen(options[k]);
        if (it[pos].kind != CI_ARRAY || it[pos].count != 2 || !value_type(it + pos + 1, CV_TEXT) ||
            it[pos + 1].v.n != len || memcmp(it[pos + 1].v.p, options[k], len) != 0 ||
            it[pos + 2].kind != CI_BOOL)
            return 0;
    }
    return 1;
}

static int schema_fields(const codec_item *it, size_t n, size_t pos) {
    if (it[pos].kind != CI_ARRAY)
        return 0;
    size_t end = after_item(it, n, pos);
    for (size_t i = pos + 1; i < end; i = after_item(it, n, i)) {
        if (!list_values(it, n, i) || it[i].count < 4 || it[i].count > 5 ||
            !value_type(it + i + 1, CV_TEXT) || !value_type(it + i + 2, CV_TEXT) ||
            !text_or_null(it + i + 3) || !text_or_null(it + i + 4) ||
            (it[i].count == 5 && !value_type(it + i + 5, CV_TEXT)))
            return 0;
    }
    return 1;
}

static int update_mask(const codec_item *it) {
    return it->kind == CI_UINT || it->kind == CI_BIGNUM || (value_type(it, CV_INT) && it->v.i > 0);
}

static size_t mask_count(const codec_item *it) {
    size_t count = 0;
    if (it->kind == CI_BIGNUM) {
        for (size_t i = 0; i < it->v.n; i++)
            for (unsigned b = it->v.p[i]; b; b >>= 1u)
                count += b & 1u;
    } else {
        for (uint64_t b = it->kind == CI_UINT ? it->u : (uint64_t)it->v.i; b; b >>= 1u)
            count += (size_t)(b & 1u);
    }
    return count;
}

static int change_fields(const codec_item *it, size_t n, int op, const size_t *f,
                         size_t *commitment) {
    if (!codec_key_items(it, n, f[2]))
        return 0;
    if (op == 9)
        return text_or_null(it + f[3]);
    if (op == 2 && !update_mask(it + f[3]))
        return 0;
    size_t p = f[op == 2 ? 4 : 3];
    if (value_type(it + p, CV_BLOB) && it[p].v.n == 32) {
        if (op == 2 && it[0].count > 5) {
            size_t to = after_item(it, n, p);
            if (!codec_key_items(it, n, to) || it[to].count != it[f[2]].count)
                return 0;
        }
        *commitment = p;
        return 1;
    }
    if (op != 2)
        return list_values(it, n, p);
    if (it[p].kind != CI_ARRAY || it[p].count != 2 || p + 1 >= n || !list_values(it, n, p + 1))
        return 0;
    size_t q = after_item(it, n, p + 1);
    return q < n && list_values(it, n, q) && it[p + 1].count == it[q].count &&
           it[q].count == mask_count(it + f[3]);
}

int codec_entry_shape(const codec_item *it, size_t n, size_t *commitment) {
    static const unsigned char required[] = {3, 4, 5, 4, 3, 4, 2, 5, 2, 4, 4};
    *commitment = SIZE_MAX;
    if (n < 2 || it[0].kind != CI_ARRAY || !nonnegative(it + 1) || it[1].v.i > 10)
        return 0;
    int op = (int)it[1].v.i;
    size_t f[5] = {1};
    for (size_t k = 1; k < required[op]; k++) {
        f[k] = after_item(it, n, f[k - 1]);
        if (f[k] >= n || it[f[k]].depth != 1)
            return 0;
    }
    const codec_item *a = it + f[1];
    switch (op) {
    case 0:
        return nonnegative(a) && a->v.i == 1 && init_fields(it, n, f[2]);
    case 4:
        return text_or_null(a) && schema_fields(it, n, f[2]);
    case 5:
        return nonnegative(a) && value_type(it + f[2], CV_TEXT) && value_type(it + f[3], CV_TEXT);
    case 6:
        return nonnegative(a);
    case 7:
        return nonnegative(a) && nonnegative(it + f[2]) && value_type(it + f[3], CV_BLOB) &&
               it[f[3]].v.n % 32 == 0 && text_or_null(it + f[4]);
    case 8:
        return value_type(a, CV_INT);
    case 10:
        return nonnegative(a) && a->v.i > 0 && value_type(it + f[2], CV_BLOB) && it[f[2]].v.n &&
               it[f[2]].v.n % 32 == 0 && value_type(it + f[3], CV_BLOB) && it[f[3]].v.n == 32;
    default:
        return nonnegative(a) && change_fields(it, n, op, f, commitment);
    }
}
