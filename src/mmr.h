/*
 * Merkle Mountain Range, MMR_SHA256 per draft-ietf-scitt-receipts-mmr-profile-01.
 * A port of the draft's Python reference; no SQLite, no allocation.
 *
 * Nodes are numbered 0, 1, 2, ... in postorder (an "index"). A "size" is a node
 * count. Accumulators (peak lists) and proofs exist only for complete sizes, where
 * every node has its parent (mmr_complete). Peaks are listed highest first.
 *
 * Hashes are passed as flat buffers: n hashes = n * MMR_HASH bytes, end to end.
 */
#ifndef LEDGER_MMR_H
#define LEDGER_MMR_H

#include <stddef.h>
#include <stdint.h>

#define MMR_HASH 32
#define MMR_MAX 64 /* most peaks in an accumulator, or nodes in a path */

/* Reads node idx into out. Returns 0, or nonzero to abort the caller. */
typedef int (*mmr_get_fn)(void *ctx, uint64_t idx, uint8_t out[MMR_HASH]);

unsigned mmr_index_height(uint64_t i);
int mmr_complete(uint64_t size);
uint64_t mmr_leaf_count(uint64_t size); /* bit h set = a peak of height h */
uint64_t mmr_size(uint64_t leaves);
uint64_t mmr_leaf_index(uint64_t e); /* node index of leaf e */

/* Peak indices of MMR(size), highest first. Returns the count, or -1 if size is not
 * complete. */
int mmr_peaks(uint64_t size, uint64_t out[MMR_MAX]);

/* Draft §4: H(0x00 || pos || H(ts_leaf_data) || entry_digest), pos = i + 1. */
void mmr_leaf_value(uint64_t i, const void *ts_leaf_data, size_t ts_len,
                    const uint8_t entry_digest[MMR_HASH], uint8_t out[MMR_HASH]);

/* Draft §2: H(pos || a || b), pos as 8 bytes big-endian. */
void mmr_hash_pospair(uint64_t pos, const uint8_t a[MMR_HASH], const uint8_t b[MMR_HASH],
                      uint8_t out[MMR_HASH]);

/* Appends leaf value f to MMR(size). Writes the new nodes to out, f first and then
 * the parents it completes, in index order. Returns how many, or -1 if size is not
 * complete or get fails. */
int mmr_append(uint64_t size, const uint8_t f[MMR_HASH], mmr_get_fn get, void *ctx,
               uint8_t out[MMR_MAX * MMR_HASH]);

/* Indices of the nodes proving node i up to its peak in MMR(size). Returns the
 * count, or -1 if i >= size or size is not complete. */
int mmr_inclusion_path(uint64_t i, uint64_t size, uint64_t out[MMR_MAX]);

/* The peak that node i (value node) reaches through path (n hashes). Returns 0, or
 * -1 if the path is too long (draft §6.1). */
int mmr_included_root(uint64_t i, const uint8_t node[MMR_HASH], const uint8_t *path, size_t n,
                      uint8_t root[MMR_HASH]);

/* 1 if node i with value node reaches a peak in acc (nacc hashes), else 0. */
int mmr_verify_inclusion(uint64_t i, const uint8_t node[MMR_HASH], const uint8_t *path, size_t n,
                         const uint8_t *acc, size_t nacc);

/* Path lengths of a consistency proof from MMR(size_from) to MMR(size_to): one per
 * peak of size_from, in accumulator order. They follow from the sizes alone, so a proof
 * can be sent as its hashes end to end. Returns the number of peaks, or -1 if a size is
 * not complete or size_from > size_to. */
int mmr_consistency_lens(uint64_t size_from, uint64_t size_to, size_t lens[MMR_MAX]);

/* Draft §8.1.1. acc_from holds the peaks of MMR(size_from); paths holds one inclusion
 * path per origin peak (lens[k] hashes each), end to end. Writes the proven peaks of
 * MMR(size_to) to roots and the number of right peaks still needed to *nright.
 * Returns the number of roots, or -1 if the proof is malformed. */
int mmr_consistent_roots(uint64_t size_from, uint64_t size_to, const uint8_t *acc_from,
                         size_t nfrom, const uint8_t *paths, const size_t *lens,
                         uint8_t roots[MMR_MAX * MMR_HASH], size_t *nright);

/* 1 if acc_to (the peaks of MMR(size_to)) extends acc_from (the peaks of
 * MMR(size_from)), given the paths from consistency proof generation, else 0. The
 * right peaks are taken from acc_to. */
int mmr_verify_consistency(uint64_t size_from, uint64_t size_to, const uint8_t *acc_from,
                           size_t nfrom, const uint8_t *acc_to, size_t nto, const uint8_t *paths,
                           const size_t *lens);

#endif
