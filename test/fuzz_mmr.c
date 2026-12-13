/*
 * libFuzzer target for the MMR verifiers, which take untrusted sizes, indices and
 * proofs. Looks for crashes and undefined behaviour (build with clang
 * -fsanitize=fuzzer,address,undefined; see `make fuzz`).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../src/mmr.h"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

static uint64_t rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int k = 0; k < 8; k++)
        v = (v << 8u) | p[k];
    return v;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    /* Header: size_from, size_to, index (8 bytes each), nfrom, nto, npath (1 byte each),
     * then nfrom path lengths (1 byte each), then hashes. */
    if (n < 27)
        return 0;
    uint64_t from = rd64(d), to = rd64(d + 8), i = rd64(d + 16);
    /* Small sizes reach the proof logic; keep some large ones for the limits. */
    if (d[24] & 1u) {
        from %= 4096;
        to %= 4096;
    }
    size_t nfrom = d[24] % MMR_MAX, nto = d[25] % MMR_MAX, npath = d[26] % MMR_MAX;
    d += 27;
    n -= 27;
    if (n < nfrom)
        return 0;
    size_t lens[MMR_MAX], total = 0;
    for (size_t k = 0; k < nfrom; k++)
        total += lens[k] = d[k] % MMR_MAX;
    d += nfrom;
    n -= nfrom;

    /* mmr.h requires the buffers to hold every hash the counts name. */
    size_t need = (nfrom + nto + total + 1 + npath) * MMR_HASH;
    if (n < need)
        return 0;
    const uint8_t *acc_from = d, *acc_to = acc_from + nfrom * MMR_HASH,
                  *paths = acc_to + nto * MMR_HASH, *node = paths + total * MMR_HASH,
                  *path = node + MMR_HASH;

    uint8_t roots[MMR_MAX * MMR_HASH];
    size_t nright;
    mmr_consistent_roots(from, to, acc_from, nfrom, paths, lens, roots, &nright);
    mmr_verify_consistency(from, to, acc_from, nfrom, acc_to, nto, paths, lens);
    mmr_verify_inclusion(i, node, path, npath, acc_to, nto);

    uint64_t idx[MMR_MAX];
    mmr_peaks(to, idx);
    mmr_inclusion_path(i, to, idx);
    mmr_leaf_count(to);
    return 0;
}
