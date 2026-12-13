/* JSON for entries and values: ledger_entry_json, and the renderer ledger_changes and
 * ledger_history share (FORMAT.md, "JSON inspection"). */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "codec.h"
#include "ledger_int.h"
SQLITE_EXTENSION_INIT3

void ledger_json_text(sqlite3_str *s, const uint8_t *p, size_t n) {
    sqlite3_str_appendchar(s, 1, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned ch = p[i];
        if (ch == '"' || ch == '\\')
            sqlite3_str_appendchar(s, 1, '\\');
        if (ch < 32)
            sqlite3_str_appendf(s, "\\u%04x", ch);
        else
            sqlite3_str_appendchar(s, 1, (char)ch);
    }
    sqlite3_str_appendchar(s, 1, '"');
}

static void bytes(sqlite3_str *s, const char *key, const uint8_t *p, size_t n) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    sqlite3_str_appendf(s, "{\"%s\":\"", key);
    for (size_t i = 0; i < n; i += 3) {
        unsigned a = p[i], b = i + 1 < n ? p[i + 1] : 0, c = i + 2 < n ? p[i + 2] : 0;
        char group[] = {digits[a >> 2u], digits[((a & 3u) << 4u) | (b >> 4u)],
                        i + 1 < n ? digits[((b & 15u) << 2u) | (c >> 6u)] : '=',
                        i + 2 < n ? digits[c & 63u] : '='};
        sqlite3_str_append(s, group, 4);
    }
    sqlite3_str_appendall(s, "\"}");
}

static void value_json(sqlite3_str *s, const codec_value *v, int commitment) {
    switch (v->type) {
    case CV_INT:
        sqlite3_str_appendf(s, "%lld", (long long)v->i);
        break;
    case CV_REAL:
        if (v->d == 0.0 && signbit(v->d))
            sqlite3_str_appendall(s, "-0.0");
        else if (isfinite(v->d)) {
            /* The shortest of 15 to 17 digits that reads back exactly: 0.1, not
             * 0.10000000000000001. ponytail: strtod follows the C locale (ISSUES.md Q11). */
            char buf[40];
            for (int digits = 15; digits <= 17; digits++) {
                sqlite3_snprintf(sizeof buf, buf, "%!.*g", digits, v->d);
                if (strtod(buf, NULL) == v->d)
                    break;
            }
            sqlite3_str_appendall(s, buf);
        } else
            sqlite3_str_appendf(s, "{\"$real\":\"%s\"}",
                                isnan(v->d) ? "NaN"
                                : v->d < 0  ? "-Infinity"
                                            : "Infinity");
        break;
    case CV_TEXT:
        if (codec_utf8(v->p, v->n))
            ledger_json_text(s, v->p, v->n);
        else
            bytes(s, "$b", v->p, v->n);
        break;
    case CV_BLOB:
        bytes(s, commitment ? "$commit" : "$b", v->p, v->n);
        break;
    default:
        sqlite3_str_appendall(s, "null");
        break;
    }
}

void ledger_json_value(sqlite3_str *s, const codec_value *v) { value_json(s, v, 0); }

/* Traversal depth is bounded by the canonical CBOR decoder. */
size_t ledger_json_item(sqlite3_str *s, const codec_item *items, size_t pos, size_t commitment) {
    const codec_item *it = &items[pos++];
    switch (it->kind) {
    case CI_ARRAY:
        sqlite3_str_appendchar(s, 1, '[');
        for (size_t i = 0; i < it->count; i++) {
            if (i)
                sqlite3_str_appendchar(s, 1, ',');
            pos = ledger_json_item(s, items, pos, commitment);
        }
        sqlite3_str_appendchar(s, 1, ']');
        break;
    case CI_UINT:
        sqlite3_str_appendf(s, "%llu", (unsigned long long)it->u);
        break;
    case CI_BIGNUM:
        bytes(s, "$uint", it->v.p, it->v.n);
        break;
    case CI_BOOL:
        sqlite3_str_appendall(s, it->u ? "true" : "false");
        break;
    default:
        value_json(s, &it->v, pos - 1 == commitment);
        break;
    }
    return pos;
}

static void fn_entry_json(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
        sqlite3_result_null(ctx);
        return;
    }
    if (sqlite3_value_type(argv[0]) != SQLITE_BLOB) {
        sqlite3_result_error(ctx, "ledger: expected a CBOR entry BLOB", -1);
        return;
    }
    const uint8_t *entry = sqlite3_value_blob(argv[0]);
    size_t len = (size_t)sqlite3_value_bytes(argv[0]);
    codec_item local[24];
    size_t n = codec_items(entry, len, local, sizeof local / sizeof *local);
    codec_item *items = local;
    if (n > sizeof local / sizeof *local) {
        items = sqlite3_malloc64((sqlite3_uint64)n * sizeof *items);
        if (!items) {
            sqlite3_result_error_nomem(ctx);
            return;
        }
        n = codec_items(entry, len, items, n);
    }
    size_t commitment = SIZE_MAX;
    if (!codec_entry_shape(items, n, &commitment)) {
        sqlite3_result_error(ctx, "ledger: invalid or noncanonical entry", -1);
    } else {
        sqlite3_str *s = sqlite3_str_new(sqlite3_context_db_handle(ctx));
        ledger_json_item(s, items, 0, commitment);
        int rc = sqlite3_str_errcode(s);
        char *json = sqlite3_str_finish(s);
        if (rc != SQLITE_OK || !json) {
            sqlite3_free(json);
            sqlite3_result_error_code(ctx, rc != SQLITE_OK ? rc : SQLITE_NOMEM);
        } else {
            sqlite3_result_text(ctx, json, -1, sqlite3_free);
        }
    }
    if (items != local)
        sqlite3_free(items);
}

int entry_json_register(sqlite3 *db) {
    return sqlite3_create_function(db, "ledger_entry_json", 1,
                                   SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS, NULL,
                                   fn_entry_json, NULL, NULL);
}
