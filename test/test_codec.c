/*
 * Entry codec: exact bytes for each entry shape, UTF-8 validation, and the canonical
 * check's accept/reject cases. No SQLite, so it also runs as wasm.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/codec.h"

#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static uint8_t buf[4096];

static size_t unhex(const char *s, uint8_t *out) {
    size_t n = 0;
    for (; s[0] && s[1]; s += 2) {
        while (*s == ' ')
            s++;
        CHECK(sscanf(s, "%2hhx", &out[n]) == 1);
        n++;
    }
    return n;
}

/* buf[0..n) equals hex and is canonical. */
static int is(size_t n, const char *hex) {
    uint8_t want[4096];
    size_t m = unhex(hex, want);
    if (n != m || memcmp(buf, want, n) != 0) {
        fprintf(stderr, "got ");
        for (size_t i = 0; i < n; i++)
            fprintf(stderr, "%02x", buf[i]);
        fprintf(stderr, "\nwant %s\n", hex);
        return 0;
    }
    return codec_canonical(buf, n);
}

static int canonical_hex(const char *hex) {
    uint8_t b[256];
    size_t n = unhex(hex, b);
    return codec_canonical(b, n);
}

#define I(v) ((codec_value){.type = CV_INT, .i = (v)})
#define R(v) ((codec_value){.type = CV_REAL, .d = (v)})
#define T(s) ((codec_value){.type = CV_TEXT, .p = (const uint8_t *)(s), .n = sizeof(s) - 1})
#define B(s) ((codec_value){.type = CV_BLOB, .p = (const uint8_t *)(s), .n = sizeof(s) - 1})
#define NUL ((codec_value){.type = CV_NULL})

int main(void) {
    /* UTF-8 */
    CHECK(codec_utf8((const uint8_t *)"", 0));
    CHECK(codec_utf8((const uint8_t *)"h\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80", 12));
    CHECK(!codec_utf8((const uint8_t *)"\xc0\xaf", 2));         /* overlong '/' */
    CHECK(!codec_utf8((const uint8_t *)"\xed\xa0\x80", 3));     /* surrogate */
    CHECK(!codec_utf8((const uint8_t *)"\xf4\x90\x80\x80", 4)); /* > U+10FFFF */
    CHECK(!codec_utf8((const uint8_t *)"\xe2\x82", 2));         /* truncated */
    CHECK(!codec_utf8((const uint8_t *)"\xff", 1));

    /* Same value means same type too. */
    CHECK(codec_same(&I(1), &I(1)) && !codec_same(&I(1), &R(1.0)) &&
          !codec_same(&R(0.0), &R(-0.0)));

    codec_value key[] = {I(42)};
    codec_value alice[] = {I(42), T("alice"), R(3.5)};
    codec_value bob[] = {I(42), T("bob"), R(3.5)};

    /* INSERT [1, 1, [42], [42, "alice", 3.5]] */
    CHECK(is(codec_row(1, 1, key, 1, NULL, alice, 3, NULL, buf, sizeof buf),
             "84 01 01 81182a 83 182a 65616c696365 f94300"));
    /* DELETE [3, 1, [42], [42, "alice", 3.5]] */
    CHECK(is(codec_row(3, 1, key, 1, alice, NULL, 3, NULL, buf, sizeof buf),
             "84 03 01 81182a 83 182a 65616c696365 f94300"));
    /* UPDATE [2, 1, [42], 0b010, [["alice"], ["bob"]]] */
    CHECK(is(codec_row(2, 1, key, 1, alice, bob, 3, NULL, buf, sizeof buf),
             "85 02 01 81182a 02 82 81 65616c696365 81 63626f62"));
    /* No column changed: nothing to log. */
    CHECK(codec_row(2, 1, key, 1, alice, alice, 3, NULL, buf, sizeof buf) == 0);
    CHECK(codec_payload(2, alice, alice, 3, buf, sizeof buf) == 0);
    /* 1 -> 1.0 is a change (type). */
    codec_value one_i[] = {I(1)}, one_r[] = {R(1.0)};
    CHECK(is(codec_row(2, 9, one_i, 1, one_i, one_r, 1, NULL, buf, sizeof buf),
             "85 02 09 8101 01 82 8101 81f93c00"));

    /* Payloads alone, as hashed in an erasable ledger. */
    CHECK(is(codec_payload(1, NULL, alice, 3, buf, sizeof buf), "83 182a 65616c696365 f94300"));
    CHECK(is(codec_payload(2, alice, bob, 3, buf, sizeof buf), "82 81 65616c696365 81 63626f62"));

    /* Erasable: P is a 32-byte byte string. */
    uint8_t h[32];
    memset(h, 0xab, sizeof h);
    CHECK(is(
        codec_row(1, 1, key, 1, NULL, alice, 3, h, buf, sizeof buf),
        "84 01 01 81182a 5820 abababababababababababababababababababababababababababababababab"));
    CHECK(is(codec_row(2, 1, key, 1, alice, bob, 3, h, buf, sizeof buf),
             "85 02 01 81182a 02 5820 "
             "abababababababababababababababababababababababababababababababab"));

    /* Masks: up to 64 columns an integer, beyond that a bignum (tag 2). */
    codec_value wide_a[70], wide_b[70];
    for (int i = 0; i < 70; i++)
        wide_a[i] = wide_b[i] = NUL;
    wide_b[63] = I(0);
    CHECK(is(codec_row(2, 1, key, 1, wide_a, wide_b, 70, NULL, buf, sizeof buf),
             "85 02 01 81182a 1b8000000000000000 82 81f6 8100"));
    wide_b[63] = NUL;
    wide_b[69] = I(0);
    CHECK(is(codec_row(2, 1, key, 1, wide_a, wide_b, 70, NULL, buf, sizeof buf),
             "85 02 01 81182a c2 49 200000000000000000 82 81f6 8100"));

    /* Every value type; TEXT that isn't UTF-8 keeps its bytes under the private tag. */
    codec_value all[] = {NUL, I(-1000), R(100000.0), R(1.1), T("\xff\xfe"), B("\x01\x02")};
    CHECK(is(codec_row(1, 300, all, 1, NULL, all, 6, NULL, buf, sizeof buf),
             "84 01 19012c 81f6 86 f6 3903e7 fa47c35000 fb3ff199999999999a d9c1ed42fffe 420102"));

    CHECK(is(codec_key(key, 1, buf, sizeof buf), "81182a"));

    /* TRACK / UNTRACK */
    CHECK(is(codec_track(1, "t", "CREATE TABLE t(a)", buf, sizeof buf),
             "84 05 01 6174 71435245415445205441424c4520742861 29"));
    CHECK(is(codec_untrack(1, buf, sizeof buf), "82 06 01"));

    /* REWIND */
    CHECK(is(codec_rewind(4, 300, (const uint8_t *)"\xab\xcd", 2, "x", buf, sizeof buf),
             "85 07 04 19012c 42abcd 6178"));
    CHECK(is(codec_rewind(4, 7, NULL, 0, NULL, buf, sizeof buf), "85 07 04 07 40 f6"));

    /* Measuring: a NULL or small buffer returns the size needed. */
    size_t need = codec_row(1, 1, key, 1, NULL, alice, 3, NULL, NULL, 0);
    CHECK(need == 18 && codec_row(1, 1, key, 1, NULL, alice, 3, NULL, buf, 4) == 18);

    /* Canonical check rejects anything an encoder wouldn't write. */
    CHECK(canonical_hex("8100"));
    CHECK(canonical_hex("80"));
    CHECK(canonical_hex("82 80 81 80"));
    CHECK(!canonical_hex(""));
    CHECK(!canonical_hex("00"));                          /* not an array */
    CHECK(!canonical_hex("81 1801"));                     /* integer not shortest */
    CHECK(!canonical_hex("82 01 1900ff"));                /* integer not shortest */
    CHECK(!canonical_hex("98 01 00"));                    /* length not shortest */
    CHECK(!canonical_hex("9f 01 ff"));                    /* indefinite length */
    CHECK(!canonical_hex("81 7f 6161 ff"));               /* indefinite string */
    CHECK(!canonical_hex("81 fa3fc00000"));               /* 1.5 as f32; f16 is shorter */
    CHECK(!canonical_hex("81 fb3ff8000000000000"));       /* 1.5 as f64 */
    CHECK(!canonical_hex("81 a0"));                       /* map */
    CHECK(!canonical_hex("81 f7"));                       /* undefined */
    CHECK(!canonical_hex("81 00 00"));                    /* trailing bytes */
    CHECK(!canonical_hex("81 00 81 00"));                 /* two items */
    CHECK(!canonical_hex("82 00"));                       /* truncated */
    CHECK(!canonical_hex("81 62 c0af"));                  /* text not UTF-8 */
    CHECK(!canonical_hex("81 d9c1ed 6161"));              /* private tag on text */
    CHECK(!canonical_hex("81 d9c1ed 426161"));            /* private tag on valid UTF-8 */
    CHECK(!canonical_hex("81 c1 00"));                    /* other tag */
    CHECK(!canonical_hex("81 c2 48 0100000000000000"));   /* bignum that fits 64 bits */
    CHECK(!canonical_hex("81 c2 49 000100000000000000")); /* bignum with leading zero */
    CHECK(canonical_hex("81 c2 49 010000000000000000"));

    printf("ok - entry codec: shapes, UTF-8, canonical checks\n");
    return 0;
}
