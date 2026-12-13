/*
 * Merkle Mountain Range, MMR_SHA256 per draft-ietf-scitt-receipts-mmr-profile-01.
 * Each function follows the draft's Python block of the same name; see mmr.h.
 */
#include "mmr.h"

#include <string.h>

#include "sha-256.h"

static unsigned bit_length(uint64_t x) { return x ? 64u - (unsigned)__builtin_clzll(x) : 0u; }

static unsigned ones_count(uint64_t x) { return (unsigned)__builtin_popcountll(x); }

/* Draft §2: heights stay below 63. Larger sizes are rejected, which also keeps every
 * shift below in range. */
#define SIZE_LIMIT (UINT64_C(1) << 62u)

unsigned mmr_index_height(uint64_t i) {
    if (i == UINT64_MAX)
        return 64; /* pos would wrap to 0; above any valid height */
    uint64_t pos = i + 1;
    while (pos & (pos + 1)) /* not all ones */
        pos = pos - (UINT64_C(1) << (bit_length(pos) - 1)) + 1;
    return bit_length(pos) - 1;
}

/* MMR(size) is complete exactly when the next node would be a leaf. */
int mmr_complete(uint64_t size) { return size < SIZE_LIMIT && mmr_index_height(size) == 0; }

uint64_t mmr_leaf_count(uint64_t size) {
    if (size >= SIZE_LIMIT)
        return 0;
    uint64_t s = size, peakmap = 0;
    for (uint64_t peaksize = (UINT64_C(1) << bit_length(s)) - 1; peaksize; peaksize >>= 1u) {
        peakmap <<= 1u;
        if (s >= peaksize) {
            s -= peaksize;
            peakmap |= 1u;
        }
    }
    return peakmap;
}

uint64_t mmr_size(uint64_t leaves) { return 2 * leaves - ones_count(leaves); }

uint64_t mmr_leaf_index(uint64_t e) { return 2 * e - ones_count(e); }

int mmr_peaks(uint64_t size, uint64_t out[MMR_MAX]) {
    if (!mmr_complete(size))
        return -1;
    /* A peak of height h covers 2^(h+1) - 1 nodes; leaf_count has bit h set for it. */
    uint64_t leaves = mmr_leaf_count(size), peak = 0;
    int n = 0;
    for (unsigned h = 62; h-- > 0;)
        if ((leaves >> h) & 1u) {
            peak += (UINT64_C(2) << h) - 1;
            out[n++] = peak - 1;
        }
    return n;
}

static void put_be64(uint8_t b[8], uint64_t v) {
    for (int k = 7; k >= 0; k--, v >>= 8u)
        b[k] = (uint8_t)v;
}

void mmr_leaf_value(uint64_t i, const void *ts_leaf_data, size_t ts_len,
                    const uint8_t entry_digest[MMR_HASH], uint8_t out[MMR_HASH]) {
    uint8_t pre[1 + 8 + MMR_HASH];
    pre[0] = 0x00;
    put_be64(pre + 1, i + 1);
    calc_sha_256(pre + 9, ts_leaf_data, ts_len);
    struct Sha_256 h;
    sha_256_init(&h, out);
    sha_256_write(&h, pre, sizeof pre);
    sha_256_write(&h, entry_digest, MMR_HASH);
    sha_256_close(&h);
}

void mmr_hash_pospair(uint64_t pos, const uint8_t a[MMR_HASH], const uint8_t b[MMR_HASH],
                      uint8_t out[MMR_HASH]) {
    uint8_t pre[8 + 2 * MMR_HASH];
    put_be64(pre, pos);
    memcpy(pre + 8, a, MMR_HASH);
    memcpy(pre + 8 + MMR_HASH, b, MMR_HASH);
    calc_sha_256(out, pre, sizeof pre);
}

/* Node idx, from storage or, if appended in this call, from out. */
static int node_at(uint64_t size, const uint8_t *out, mmr_get_fn get, void *ctx, uint64_t idx,
                   uint8_t buf[MMR_HASH]) {
    if (idx >= size) {
        memcpy(buf, out + (idx - size) * MMR_HASH, MMR_HASH);
        return 0;
    }
    return get(ctx, idx, buf);
}

int mmr_append(uint64_t size, const uint8_t f[MMR_HASH], mmr_get_fn get, void *ctx,
               uint8_t out[MMR_MAX * MMR_HASH]) {
    if (!mmr_complete(size))
        return -1;
    memcpy(out, f, MMR_HASH);
    int n = 1;
    for (uint64_t i = size + 1, g = 0; mmr_index_height(i) > g; i++, g++, n++) {
        uint8_t l[MMR_HASH], r[MMR_HASH];
        if (node_at(size, out, get, ctx, i - (UINT64_C(2) << g), l) ||
            node_at(size, out, get, ctx, i - 1, r))
            return -1;
        mmr_hash_pospair(i + 1, l, r, out + (size_t)n * MMR_HASH);
    }
    return n;
}

int mmr_inclusion_path(uint64_t i, uint64_t size, uint64_t out[MMR_MAX]) {
    if (i >= size || !mmr_complete(size))
        return -1;
    int n = 0;
    for (unsigned g = mmr_index_height(i);; g++) {
        uint64_t off = UINT64_C(2) << g, sibling;
        if (mmr_index_height(i + 1) > g) { /* i is a right child */
            sibling = i - off + 1;
            i += 1;
        } else {
            sibling = i + off - 1;
            i += off;
        }
        if (sibling >= size)
            return n;
        out[n++] = sibling;
    }
}

int mmr_included_root(uint64_t i, const uint8_t node[MMR_HASH], const uint8_t *path, size_t n,
                      uint8_t root[MMR_HASH]) {
    unsigned g = mmr_index_height(i);
    if (g + n > 62)
        return -1;
    uint8_t cur[MMR_HASH];
    memcpy(cur, node, MMR_HASH);
    for (size_t k = 0; k < n; k++, g++) {
        const uint8_t *sibling = path + k * MMR_HASH;
        if (mmr_index_height(i + 1) > g) {
            i += 1;
            mmr_hash_pospair(i + 1, sibling, cur, cur);
        } else {
            i += UINT64_C(2) << g;
            mmr_hash_pospair(i + 1, cur, sibling, cur);
        }
    }
    memcpy(root, cur, MMR_HASH);
    return 0;
}

int mmr_verify_inclusion(uint64_t i, const uint8_t node[MMR_HASH], const uint8_t *path, size_t n,
                         const uint8_t *acc, size_t nacc) {
    uint8_t root[MMR_HASH];
    if (mmr_included_root(i, node, path, n, root))
        return 0;
    for (size_t k = 0; k < nacc; k++)
        if (!memcmp(root, acc + k * MMR_HASH, MMR_HASH))
            return 1;
    return 0;
}

int mmr_consistency_lens(uint64_t size_from, uint64_t size_to, size_t lens[MMR_MAX]) {
    if (size_from > size_to || !mmr_complete(size_from) || !mmr_complete(size_to))
        return -1;
    uint64_t lfrom = mmr_leaf_count(size_from), lto = mmr_leaf_count(size_to);
    int split = (int)bit_length(lfrom ^ lto) - 1, n = 0;
    for (int h = 61; h >= 0; h--)
        if ((lfrom >> (unsigned)h) & 1u)
            lens[n++] = h > split ? 0 : (size_t)(split - h);
    return n;
}

int mmr_consistent_roots(uint64_t size_from, uint64_t size_to, const uint8_t *acc_from,
                         size_t nfrom, const uint8_t *paths, const size_t *lens,
                         uint8_t roots[MMR_MAX * MMR_HASH], size_t *nright) {
    if (size_to <= size_from || !mmr_complete(size_to) || !mmr_complete(size_from))
        return -1;
    uint64_t lto = mmr_leaf_count(size_to), lfrom = mmr_leaf_count(size_from);
    if (mmr_size(lto) != size_to || mmr_size(lfrom) != size_from || nfrom != ones_count(lfrom))
        return -1;
    size_t nto = ones_count(lto), nroots = 0, k = 0;
    if (lfrom == 0) {
        *nright = nto;
        return 0;
    }
    int split = (int)bit_length(lfrom ^ lto) - 1;
    uint64_t offset = 0;

    /* Origin peaks above the split are target peaks; their paths must be empty. */
    for (int h = (int)bit_length(lfrom) - 1; h > split; h--) {
        if (!((lfrom >> (unsigned)h) & 1u))
            continue;
        if (lens[k] != 0)
            return -1;
        memcpy(roots + nroots++ * MMR_HASH, acc_from + k * MMR_HASH, MMR_HASH);
        offset += (UINT64_C(2) << (unsigned)h) - 1;
        k++;
    }

    /* Origin peaks below the split must all prove the same target peak of height split. */
    size_t above = nroots;
    uint8_t root[MMR_HASH] = {0}, proven[MMR_HASH];
    for (int h = split - 1; h >= 0; h--) {
        if (!((lfrom >> (unsigned)h) & 1u))
            continue;
        if (lens[k] != (size_t)(split - h))
            return -1;
        uint64_t subtree = (UINT64_C(2) << (unsigned)h) - 1;
        if (mmr_included_root(offset + subtree - 1, acc_from + k * MMR_HASH, paths, lens[k],
                              proven))
            return -1;
        paths += lens[k] * MMR_HASH;
        if (k == above)
            memcpy(root, proven, MMR_HASH);
        else if (memcmp(proven, root, MMR_HASH) != 0)
            return -1;
        offset += subtree;
        k++;
    }
    if (nfrom > above)
        memcpy(roots + nroots++ * MMR_HASH, root, MMR_HASH);
    *nright = nto - nroots;
    return (int)nroots;
}

int mmr_verify_consistency(uint64_t size_from, uint64_t size_to, const uint8_t *acc_from,
                           size_t nfrom, const uint8_t *acc_to, size_t nto, const uint8_t *paths,
                           const size_t *lens) {
    if (size_from == size_to)
        return mmr_complete(size_from) && nfrom == nto &&
               (nfrom == 0 || !memcmp(acc_from, acc_to, nfrom * MMR_HASH)) &&
               nfrom == ones_count(mmr_leaf_count(size_from));
    uint8_t roots[MMR_MAX * MMR_HASH];
    size_t nright;
    int nr = mmr_consistent_roots(size_from, size_to, acc_from, nfrom, paths, lens, roots, &nright);
    return nr >= 0 && (size_t)nr + nright == nto &&
           (nr == 0 || !memcmp(roots, acc_to, (size_t)nr * MMR_HASH));
}
