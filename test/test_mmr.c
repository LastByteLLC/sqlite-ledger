/*
 * MMR checks: the draft's Appendix A leaf values, the SCITT WG known answers
 * (test/mmr_vectors.h), then every inclusion and consistency proof over a range of
 * sizes, with tampering.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/mmr.h"
#include "mmr_vectors.h"
#include "sha-256.h"

#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define LEAVES 1024
#define NODES (2 * LEAVES - 1)

static uint8_t mmr[NODES][MMR_HASH];
static uint64_t mmr_n;

static int get(void *ctx, uint64_t idx, uint8_t out[MMR_HASH]) {
    (void)ctx;
    if (idx >= mmr_n)
        return 1;
    memcpy(out, mmr[idx], MMR_HASH);
    return 0;
}

static void unhex(const char *s, uint8_t *out) {
    for (size_t k = 0; k < strlen(s) / 2; k++)
        CHECK(sscanf(s + 2 * k, "%2hhx", &out[k]) == 1);
}

static int eq_hex(const uint8_t *h, const char *s) {
    uint8_t b[MMR_HASH];
    unhex(s, b);
    return !memcmp(h, b, MMR_HASH);
}

/* Leaf n as in known-answers.json: entry digest = SHA-256(n as 8-byte big-endian). */
static void append_leaf(uint64_t n) {
    uint8_t be[8], digest[MMR_HASH], f[MMR_HASH], out[MMR_MAX * MMR_HASH];
    for (int k = 0; k < 8; k++)
        be[k] = (uint8_t)(n >> (56 - 8 * k));
    calc_sha_256(digest, be, 8);
    mmr_leaf_value(mmr_leaf_index(n), "", 0, digest, f);
    CHECK(mmr_leaf_index(n) == mmr_n);
    int c = mmr_append(mmr_n, f, get, NULL, out);
    CHECK(c >= 1);
    memcpy(mmr[mmr_n], out, (size_t)c * MMR_HASH);
    mmr_n += (uint64_t)c;
    CHECK(mmr_complete(mmr_n) && mmr_size(n + 1) == mmr_n && mmr_leaf_count(mmr_n) == n + 1);
}

static int accumulator(uint64_t size, uint8_t *acc) {
    uint64_t p[MMR_MAX];
    int n = mmr_peaks(size, p);
    for (int k = 0; k < n; k++)
        memcpy(acc + k * MMR_HASH, mmr[p[k]], MMR_HASH);
    return n;
}

/* Consistency proof paths from size a to size b, as a prover builds them. */
static int consistency_paths(uint64_t a, uint64_t b, uint8_t *paths, size_t *lens) {
    uint64_t p[MMR_MAX], path[MMR_MAX];
    int n = mmr_peaks(a, p), off = 0;
    for (int k = 0; k < n; k++) {
        int len = mmr_inclusion_path(p[k], b, path);
        CHECK(len >= 0);
        lens[k] = (size_t)len;
        for (int j = 0; j < len; j++, off++)
            memcpy(paths + off * MMR_HASH, mmr[path[j]], MMR_HASH);
    }
    return off;
}

static void draft_appendix_a(void) {
    uint8_t digest[MMR_HASH], f[MMR_HASH], ts[9];
    calc_sha_256(digest, "content-1", 9);
    CHECK(eq_hex(digest, "1ef0ae7bbe4ce6c99ab744fe8c27582178d69c660538ef6a4b201cf5a944e17a"));
    mmr_leaf_value(0, "", 0, digest, f);
    CHECK(eq_hex(f, "60221d6ea9c3744053e7d4d82925dfef8c95e2dc23b89a19000b83a020a34823"));
    mmr_leaf_value(7, "", 0, digest, f);
    CHECK(eq_hex(f, "3c3d7e81366a85002245413041b304e7fa4e9f4b2b1909bed538b85484848293"));
    unhex("010102030405060708", ts);
    mmr_leaf_value(0, ts, 9, digest, f);
    CHECK(eq_hex(f, "a6e76b79ceb889049edbc78abd0b144c9b414759e7d36a6fca6bce9a0a6d7176"));
    mmr_leaf_value(7, ts, 9, digest, f);
    CHECK(eq_hex(f, "ce6e7a53b94b5a566fc8c006a352b8a3afa69b97d56fd25f4486bd99de18714b"));
}

static void known_answers(void) {
    for (size_t k = 0; k < sizeof MMR39_NODES / sizeof *MMR39_NODES; k++)
        CHECK(eq_hex(mmr[k], MMR39_NODES[k]));

    for (size_t v = 0; v < sizeof INCLUSION / sizeof *INCLUSION; v++) {
        uint64_t path[MMR_MAX];
        uint8_t hashes[MMR_MAX * MMR_HASH], root[MMR_HASH];
        int n = mmr_inclusion_path(INCLUSION[v].index, INCLUSION[v].size, path);
        CHECK(n == INCLUSION[v].n);
        for (int k = 0; k < n; k++) {
            CHECK(eq_hex(mmr[path[k]], INCLUSION[v].path[k]));
            memcpy(hashes + k * MMR_HASH, mmr[path[k]], MMR_HASH);
        }
        CHECK(eq_hex(mmr[INCLUSION[v].index], INCLUSION[v].node));
        CHECK(mmr_included_root(INCLUSION[v].index, mmr[INCLUSION[v].index], hashes, (size_t)n,
                                root) == 0);
        CHECK(eq_hex(root, INCLUSION[v].root));
    }

    for (size_t v = 0; v < sizeof CONSISTENCY / sizeof *CONSISTENCY; v++) {
        uint8_t acc_from[MMR_MAX * MMR_HASH], acc_to[MMR_MAX * MMR_HASH],
            paths[MMR_MAX * MMR_MAX * MMR_HASH], roots[MMR_MAX * MMR_HASH];
        size_t lens[MMR_MAX], nright;
        const struct con_vec *c = &CONSISTENCY[v];
        CHECK(accumulator(c->from, acc_from) == c->nfrom);
        CHECK(accumulator(c->to, acc_to) == c->nto);
        for (int k = 0; k < c->nfrom; k++)
            CHECK(eq_hex(acc_from + k * MMR_HASH, c->acc_from[k]));
        for (int k = 0; k < c->nto; k++)
            CHECK(eq_hex(acc_to + k * MMR_HASH, c->acc_to[k]));
        int np = consistency_paths(c->from, c->to, paths, lens);
        for (int k = 0; k < np; k++)
            CHECK(eq_hex(paths + k * MMR_HASH, c->paths[k]));
        for (int k = 0; k < c->nfrom; k++)
            CHECK(lens[k] == c->lens[k]);
        CHECK(mmr_consistent_roots(c->from, c->to, acc_from, (size_t)c->nfrom, paths, lens, roots,
                                   &nright) == c->nroots);
        CHECK(nright == c->nright);
        for (int k = 0; k < c->nroots; k++)
            CHECK(eq_hex(roots + k * MMR_HASH, c->roots[k]));
        CHECK(mmr_verify_consistency(c->from, c->to, acc_from, (size_t)c->nfrom, acc_to,
                                     (size_t)c->nto, paths, lens));
    }

    /* Draft §12: the fold alone accepts these declared sizes. */
    for (size_t v = 0; v < sizeof CONFUSABLE / sizeof *CONFUSABLE; v++) {
        uint8_t acc_from[MMR_MAX * MMR_HASH], paths[MMR_MAX * MMR_MAX * MMR_HASH],
            roots[MMR_MAX * MMR_HASH];
        size_t lens[MMR_MAX], nright;
        int nfrom = accumulator(CONFUSABLE[v].from, acc_from);
        consistency_paths(CONFUSABLE[v].from, CONFUSABLE[v].honest, paths, lens);
        CHECK(mmr_consistent_roots(CONFUSABLE[v].from, CONFUSABLE[v].declared, acc_from,
                                   (size_t)nfrom, paths, lens, roots,
                                   &nright) == CONFUSABLE[v].nroots);
        CHECK(nright == CONFUSABLE[v].nright);
        for (int k = 0; k < CONFUSABLE[v].nroots; k++)
            CHECK(eq_hex(roots + k * MMR_HASH, CONFUSABLE[v].roots[k]));
    }
}

/* Every node proves to a peak of MMR(size); a flipped bit in the node or path fails. */
static void inclusion_all(uint64_t size) {
    uint8_t acc[MMR_MAX * MMR_HASH], hashes[MMR_MAX * MMR_HASH], node[MMR_HASH];
    uint64_t path[MMR_MAX];
    int na = accumulator(size, acc);
    CHECK(na == __builtin_popcountll(mmr_leaf_count(size)));
    for (uint64_t i = 0; i < size; i++) {
        int n = mmr_inclusion_path(i, size, path);
        CHECK(n >= 0);
        for (int k = 0; k < n; k++)
            memcpy(hashes + k * MMR_HASH, mmr[path[k]], MMR_HASH);
        CHECK(mmr_verify_inclusion(i, mmr[i], hashes, (size_t)n, acc, (size_t)na));
        memcpy(node, mmr[i], MMR_HASH);
        node[0] ^= 1;
        CHECK(!mmr_verify_inclusion(i, node, hashes, (size_t)n, acc, (size_t)na));
        if (n) {
            hashes[(size_t)(n - 1) * MMR_HASH + 31] ^= 0x80;
            CHECK(!mmr_verify_inclusion(i, mmr[i], hashes, (size_t)n, acc, (size_t)na));
        }
    }
}

static void consistency_pair(uint64_t a, uint64_t b) {
    uint8_t acc_a[MMR_MAX * MMR_HASH], acc_b[MMR_MAX * MMR_HASH],
        paths[MMR_MAX * MMR_MAX * MMR_HASH];
    size_t lens[MMR_MAX];
    int na = accumulator(a, acc_a), nb = accumulator(b, acc_b);
    int np = consistency_paths(a, b, paths, lens);
    size_t want[MMR_MAX];
    CHECK(mmr_consistency_lens(a, b, want) == na);
    for (int k = 0; k < na; k++)
        CHECK(want[k] == lens[k]);
    CHECK(mmr_verify_consistency(a, b, acc_a, (size_t)na, acc_b, (size_t)nb, paths, lens));
    if (na == 0) /* the empty tree is consistent with any accumulator */
        return;
    /* The first new peak is proven from the old peaks. (Right peaks are new data: no
     * consistency proof can vouch for them.) */
    acc_b[0] ^= 1;
    CHECK(!mmr_verify_consistency(a, b, acc_a, (size_t)na, acc_b, (size_t)nb, paths, lens));
    acc_b[0] ^= 1;
    acc_a[0] ^= 1;
    CHECK(!mmr_verify_consistency(a, b, acc_a, (size_t)na, acc_b, (size_t)nb, paths, lens));
    acc_a[0] ^= 1;
    if (np) {
        paths[0] ^= 1;
        CHECK(!mmr_verify_consistency(a, b, acc_a, (size_t)na, acc_b, (size_t)nb, paths, lens));
    }
}

int main(void) {
    draft_appendix_a();

    CHECK(mmr_complete(0) && mmr_peaks(0, NULL) == 0 && mmr_leaf_count(0) == 0);
    for (uint64_t n = 0; n < LEAVES; n++)
        append_leaf(n);
    CHECK(mmr_n == NODES);
    CHECK(!mmr_complete(2) && mmr_inclusion_path(0, 2, (uint64_t[MMR_MAX]){0}) == -1);

    known_answers();

    /* ponytail: every node at every size up to 2^8 leaves, and every pair up to 2^7.
     * The full 2^10 sweep takes ~6 s (longer under sanitizers); the sizes near 2^10
     * and the pairs ending at 2^10 cover the taller paths. */
    for (uint64_t l = 1; l <= 256; l++)
        inclusion_all(mmr_size(l));
    for (uint64_t l = LEAVES - 3; l <= LEAVES; l++)
        inclusion_all(mmr_size(l));

    for (uint64_t a = 0; a <= 128; a++)
        for (uint64_t b = a; b <= 128; b++)
            consistency_pair(mmr_size(a), mmr_size(b));
    for (uint64_t a = 0; a <= LEAVES; a++)
        consistency_pair(mmr_size(a), mmr_size(LEAVES));

    printf("ok - mmr draft vectors, known answers, inclusion and consistency proofs\n");
    return 0;
}
