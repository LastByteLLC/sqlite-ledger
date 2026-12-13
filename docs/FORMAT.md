# sqlite-ledger format

The exact bytes a verifier needs. [DESIGN.md](DESIGN.md) covers why.

Format version: **1** (draft, not yet frozen).

## 1. Tree

The tree is an MMR exactly as in
[draft-ietf-scitt-receipts-mmr-profile-01](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/)
with `MMR_SHA256`. `src/mmr.c` is a direct port of the draft's Python, and `make test` checks it
against the draft's Appendix A and the working group's known answers
(`tools/known-answers.json` at commit `9a59a3d` of
[ietf-wg-scitt/draft-ietf-scitt-receipts-mmr-profile](https://github.com/ietf-wg-scitt/draft-ietf-scitt-receipts-mmr-profile),
converted by `tools/mmr_vectors.py`).

### Numbering

- Nodes are numbered from 0 in postorder; the **index** of a node never changes. `pos` = index + 1.
- A **size** is a node count. Only **complete** sizes (every node has its parent) have an
  accumulator or proofs. Leaf `e` (0-based, = `_ledger.seq`) is node `2e − popcount(e)`; after it
  is appended, the size is `2(e+1) − popcount(e+1)`.
- Sizes are limited to below 2⁶², so peak heights stay below 63 (draft §2).

### Hashes

`H` is SHA-256. `be64(x)` is `x` as 8 bytes, big-endian. `||` is concatenation.

```
leaf  = H(0x00 || be64(pos) || H(ts_leaf_data) || entry_digest)     # 73 bytes in
node  = H(be64(pos) || left || right)                                # 72 bytes in
```

For the ledger:

- `entry_digest = H(entry)`, where `entry` is the `_ledger.entry` BLOB (section 2).
- `ts_leaf_data` is empty, so `H(ts_leaf_data)` is always
  `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855`. Timestamps live inside the
  entries (`TXN`), where they are hashed anyway.

The leaf includes its own position, so the same entry at two positions has two different leaf
values, and a leaf can't be passed off as an interior node (their inputs differ in length).

### Accumulator

The accumulator of a size is its peaks' values, **highest peak first**: `popcount(leaves)` hashes,
where `leaves` has bit `h` set for each peak of height `h`. It is the ledger's commitment; there is
no single root.

### Proofs as SQL values

The SQL functions (build step 6) pass hashes as BLOBs of 32-byte values end to end:

| Value | Bytes |
|-------|-------|
| Accumulator | peaks, highest first |
| Inclusion proof of node `i` in size `s` | the path from `i` up to its peak (draft §5 `inclusion-path`); may be empty |
| Consistency proof from size `a` to size `b` | the inclusion path of each peak of `a`, in accumulator order, concatenated (draft §7 `consistency-paths`) |

A consistency proof needs no lengths: a peak of `a` higher than the split bit
(`bit_length(leaves_a XOR leaves_b) − 1`) has an empty path, and a peak of height `h` below it has
a path of `split − h` hashes. The right peaks of `b` (draft §7 `right-peaks`) come from `b`'s
accumulator, which the verifier is given.

The draft's CBOR/COSE receipts can be built from these values later without changing any hash.

### What a consistency proof does not prove

- **The right peaks.** The peaks of `b` to the right of the proven ones hold new entries; no
  proof about `a` can vouch for them.
- **The size `b`.** A few wrong sizes fold to the same roots (draft §12, and the `confusable_sizes`
  known answers). Take `b` from the same trusted source as `b`'s accumulator, never from the
  party being checked.
- **Anything, from size 0.** The empty tree is consistent with every accumulator.

## 2. Entries

Each `_ledger.entry` is one deterministic CBOR array whose first element is the entry type. The
full list is owned by build step 2; until then
[DESIGN.md](DESIGN.md#entry-format-deterministic-cbor) is the reference. The two entries storage
writes itself are fixed here.

### INIT (seq 0)

```
[0, format_version, [[name, value], ...]]
```

Options are sorted by name (bytewise) and every known option is present. Format version 1 has
two, both booleans. The default ledger's entry is 27 bytes:

```
83                          array(3)
   00                       INIT
   01                       format_version 1
   82                       array(2)
      82 68 6572617361626c65 f4         ["erasable", false]
      82 69 726f775f696e646578 f4       ["row_index", false]
```

A reader must refuse a log whose `INIT` has a version or option name it doesn't know.

### TXN

```
[8, ts]        ts = milliseconds since 1970-01-01 UTC, from SQLite's clock
```

Every entry after `INIT` belongs to the nearest `TXN` before it. Each transaction that writes to
the ledger starts with exactly one; a `ROLLBACK TO` that removes it causes a new one to be written.
`INIT` is not preceded by a `TXN`. A present-day timestamp needs 8 bytes, so a `TXN` entry is
11 bytes (`82 08 1b` + 8).
