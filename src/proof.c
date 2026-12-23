/*
 * Proof functions. Sizes count entries (leaves); proofs, peaks and accumulators are
 * BLOBs of 32-byte hashes end to end (fileformat.md §2, "Proofs as SQL values").
 *
 *   ledger_prove(seq [, size])                -> inclusion proof of entry seq
 *   ledger_consistency(old [, new])           -> consistency proof from old to new
 *   ledger_verify_inclusion(entry, seq, size, proof, peaks)          -> 1 or 0
 *   ledger_verify_consistency(old, new, proof, old_peaks, new_peaks) -> 1 or 0
 *
 * The verify functions read no database: they need only their arguments.
 */
#include <string.h>

#include "ledger_int.h"
#include "mmr.h"
SQLITE_EXTENSION_INIT3

/* Keeps every tree size below mmr.c's limit (2^62 nodes). */
#define MAX_LEAVES (INT64_C(1) << 60)

static int int_arg(sqlite3_value *v, sqlite3_int64 lo, sqlite3_int64 hi, sqlite3_int64 *out) {
    if (sqlite3_value_type(v) != SQLITE_INTEGER)
        return 0;
    *out = sqlite3_value_int64(v);
    return *out >= lo && *out <= hi;
}

static int current_size(sqlite3_context *ctx, sqlite3_int64 *leaves) {
    char *err = NULL;
    int rc = ledger_leaves(sqlite3_user_data(ctx), leaves, &err);
    if (rc != SQLITE_OK)
        ledger_result_error(ctx, rc, err);
    return rc == SQLITE_OK;
}

static void range_error(sqlite3_context *ctx, const char *what, sqlite3_int64 lo,
                        sqlite3_int64 hi) {
    ledger_result_error(
        ctx, SQLITE_RANGE,
        sqlite3_mprintf("ledger: %s must be an integer from %lld to %lld", what, lo, hi));
}

/* Appends the hashes of nodes idx[0..n) to out. Returns 0, or 1 if one can't be read. */
static int read_nodes(ledger_reader *r, const uint64_t *idx, int n, uint8_t *out) {
    for (int k = 0; k < n; k++)
        if (ledger_read_node(r, idx[k], out + (size_t)k * MMR_HASH))
            return 1;
    return 0;
}

static void corrupt(sqlite3_context *ctx) {
    ledger_result_error(
        ctx, SQLITE_CORRUPT,
        sqlite3_mprintf("ledger: a tree node is missing or malformed; run ledger_check()"));
}

static void fn_prove(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    ledger *L = sqlite3_user_data(ctx);
    sqlite3_int64 cur, size, seq;
    if (!current_size(ctx, &cur))
        return;
    size = cur;
    if (argc == 2 && !int_arg(argv[1], 1, cur, &size)) {
        range_error(ctx, "size", 1, cur);
        return;
    }
    if (!int_arg(argv[0], 0, size - 1, &seq)) {
        range_error(ctx, "seq", 0, size - 1);
        return;
    }
    uint64_t path[MMR_MAX];
    uint8_t out[MMR_MAX * MMR_HASH];
    int n = mmr_inclusion_path(mmr_leaf_index((uint64_t)seq), mmr_size((uint64_t)size), path);
    ledger_reader r = {L->db, NULL, NULL};
    int bad = n < 0 || read_nodes(&r, path, n, out);
    ledger_reader_close(&r);
    if (bad)
        corrupt(ctx);
    else
        sqlite3_result_blob(ctx, out, n * MMR_HASH, SQLITE_TRANSIENT);
}

static void fn_consistency(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    ledger *L = sqlite3_user_data(ctx);
    sqlite3_int64 cur, from, to;
    if (!current_size(ctx, &cur))
        return;
    to = cur;
    if (argc == 2 && !int_arg(argv[1], 0, cur, &to)) {
        range_error(ctx, "new size", 0, cur);
        return;
    }
    if (!int_arg(argv[0], 0, to, &from)) {
        range_error(ctx, "old size", 0, to);
        return;
    }
    uint64_t sfrom = mmr_size((uint64_t)from), sto = mmr_size((uint64_t)to), peaks[MMR_MAX],
             path[MMR_MAX];
    size_t lens[MMR_MAX], total = 0;
    int n = mmr_consistency_lens(sfrom, sto, lens);
    for (int k = 0; k < n; k++)
        total += lens[k];
    uint8_t *out = sqlite3_malloc64(total * MMR_HASH + 1);
    if (!out) {
        sqlite3_result_error_nomem(ctx);
        return;
    }
    mmr_peaks(sfrom, peaks);
    ledger_reader r = {L->db, NULL, NULL};
    int bad = n < 0;
    uint8_t *p = out;
    for (int k = 0; !bad && k < n; k++) {
        int m = mmr_inclusion_path(peaks[k], sto, path);
        bad = m != (int)lens[k] || read_nodes(&r, path, m, p);
        p += (size_t)m * MMR_HASH;
    }
    ledger_reader_close(&r);
    if (bad)
        corrupt(ctx);
    else
        sqlite3_result_blob64(ctx, out, total * MMR_HASH, SQLITE_TRANSIENT);
    sqlite3_free(out);
}

/* A BLOB argument holding whole hashes, at most MMR_MAX of them. */
static int hashes_arg(sqlite3_value *v, const uint8_t **p, size_t *n) {
    if (sqlite3_value_type(v) != SQLITE_BLOB)
        return 0;
    int bytes = sqlite3_value_bytes(v);
    *p = sqlite3_value_blob(v);
    *n = (size_t)bytes / MMR_HASH;
    return bytes % MMR_HASH == 0 && *n <= MMR_MAX;
}

static int any_null(int argc, sqlite3_value **argv) {
    for (int k = 0; k < argc; k++)
        if (sqlite3_value_type(argv[k]) == SQLITE_NULL)
            return 1;
    return 0;
}

static void fn_verify_inclusion(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    if (any_null(argc, argv))
        return; /* NULL */
    sqlite3_int64 seq, size;
    const uint8_t *proof, *peaks;
    size_t nproof, npeaks;
    uint64_t idx[MMR_MAX];
    int ok = sqlite3_value_type(argv[0]) == SQLITE_BLOB && int_arg(argv[2], 1, MAX_LEAVES, &size) &&
             int_arg(argv[1], 0, size - 1, &seq) && hashes_arg(argv[3], &proof, &nproof) &&
             hashes_arg(argv[4], &peaks, &npeaks) &&
             mmr_peaks(mmr_size((uint64_t)size), idx) == (int)npeaks;
    if (ok) {
        const void *entry = sqlite3_value_blob(argv[0]);
        uint8_t leaf[MMR_HASH];
        ledger_leaf_value((uint64_t)seq, entry ? entry : "", (size_t)sqlite3_value_bytes(argv[0]),
                          leaf);
        ok =
            mmr_verify_inclusion(mmr_leaf_index((uint64_t)seq), leaf, proof, nproof, peaks, npeaks);
    }
    sqlite3_result_int(ctx, ok);
}

static void fn_verify_consistency(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    if (any_null(argc, argv))
        return; /* NULL */
    sqlite3_int64 from, to;
    const uint8_t *proof, *acc_from, *acc_to;
    size_t lens[MMR_MAX], total = 0, nfrom, nto;
    int ok = int_arg(argv[1], 0, MAX_LEAVES, &to) && int_arg(argv[0], 0, to, &from) &&
             hashes_arg(argv[3], &acc_from, &nfrom) && hashes_arg(argv[4], &acc_to, &nto) &&
             sqlite3_value_type(argv[2]) == SQLITE_BLOB;
    if (ok) {
        uint64_t sfrom = mmr_size((uint64_t)from), sto = mmr_size((uint64_t)to);
        int n = mmr_consistency_lens(sfrom, sto, lens);
        for (int k = 0; k < n; k++)
            total += lens[k];
        proof = sqlite3_value_blob(argv[2]);
        ok = n == (int)nfrom && (size_t)sqlite3_value_bytes(argv[2]) == total * MMR_HASH &&
             mmr_verify_consistency(sfrom, sto, acc_from, nfrom, acc_to, nto, proof, lens);
    }
    sqlite3_result_int(ctx, ok);
}

int proof_register(sqlite3 *db, ledger *L) {
    static const struct {
        const char *name;
        int nargs, pure;
        void (*fn)(sqlite3_context *, int, sqlite3_value **);
    } F[] = {
        {"ledger_prove", 1, 0, fn_prove},
        {"ledger_prove", 2, 0, fn_prove},
        {"ledger_consistency", 1, 0, fn_consistency},
        {"ledger_consistency", 2, 0, fn_consistency},
        {"ledger_verify_inclusion", 5, 1, fn_verify_inclusion},
        {"ledger_verify_consistency", 5, 1, fn_verify_consistency},
    };
    int rc = SQLITE_OK;
    for (size_t k = 0; rc == SQLITE_OK && k < sizeof F / sizeof *F; k++)
        rc = sqlite3_create_function(db, F[k].name, F[k].nargs,
                                     SQLITE_UTF8 |
                                         (F[k].pure ? SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS : 0),
                                     F[k].pure ? NULL : L, F[k].fn, NULL, NULL);
    return rc;
}
