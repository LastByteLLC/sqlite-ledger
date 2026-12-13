/*
 * Checks the vendored QCBOR produces the deterministic (RFC 8949 §4.2.1)
 * encodings the ledger format depends on, using RFC 8949 Appendix A examples.
 */
#include "qcbor/qcbor_encode.h"
#include <stdio.h>
#include <string.h>

typedef void (*encode_fn)(QCBOREncodeContext *);

static int check(const char *name, encode_fn fn, const char *want, size_t want_len) {
    uint8_t buf[64];
    QCBOREncodeContext ctx;
    UsefulBufC out;
    QCBOREncode_Init(&ctx, (UsefulBuf){buf, sizeof buf});
    fn(&ctx);
    if (QCBOREncode_Finish(&ctx, &out) != QCBOR_SUCCESS || out.len != want_len ||
        memcmp(out.ptr, want, want_len) != 0) {
        fprintf(stderr, "FAIL %s: got", name);
        for (size_t i = 0; i < out.len; i++) {
            fprintf(stderr, " %02x", ((const uint8_t *)out.ptr)[i]);
        }
        fprintf(stderr, "\n");
        return 1;
    }
    return 0;
}

static void int_23(QCBOREncodeContext *c) { QCBOREncode_AddInt64(c, 23); }
static void int_24(QCBOREncodeContext *c) { QCBOREncode_AddInt64(c, 24); }
static void int_neg1000(QCBOREncodeContext *c) { QCBOREncode_AddInt64(c, -1000); }
static void int_max(QCBOREncodeContext *c) { QCBOREncode_AddInt64(c, INT64_MAX); }
static void int_min(QCBOREncodeContext *c) { QCBOREncode_AddInt64(c, INT64_MIN); }
static void f_1_5(QCBOREncodeContext *c) { QCBOREncode_AddDouble(c, 1.5); }
static void f_100000(QCBOREncodeContext *c) { QCBOREncode_AddDouble(c, 100000.0); }
static void f_1_1(QCBOREncodeContext *c) { QCBOREncode_AddDouble(c, 1.1); }
static void f_neg0(QCBOREncodeContext *c) { QCBOREncode_AddDouble(c, -0.0); }
static void null_(QCBOREncodeContext *c) { QCBOREncode_AddNULL(c); }
static void arr(QCBOREncodeContext *c) {
    QCBOREncode_OpenArray(c);
    QCBOREncode_AddInt64(c, 1);
    QCBOREncode_AddText(c, UsefulBuf_FROM_SZ_LITERAL("a"));
    QCBOREncode_AddBytes(c, (UsefulBufC){"\x01\x02", 2});
    QCBOREncode_CloseArray(c);
}

#define CHECK(fn, bytes) check(#fn, fn, bytes, sizeof(bytes) - 1)

int main(void) {
    int failures = 0;
    failures += CHECK(int_23, "\x17");
    failures += CHECK(int_24, "\x18\x18");
    failures += CHECK(int_neg1000, "\x39\x03\xe7");
    failures += CHECK(int_max, "\x1b\x7f\xff\xff\xff\xff\xff\xff\xff");
    failures += CHECK(int_min, "\x3b\x7f\xff\xff\xff\xff\xff\xff\xff");
    failures += CHECK(f_1_5, "\xf9\x3e\x00");                         /* shortest: half */
    failures += CHECK(f_100000, "\xfa\x47\xc3\x50\x00");              /* shortest: single */
    failures += CHECK(f_1_1, "\xfb\x3f\xf1\x99\x99\x99\x99\x99\x9a"); /* needs double */
    failures += CHECK(f_neg0, "\xf9\x80\x00");
    failures += CHECK(null_, "\xf6");
    failures += CHECK(arr, "\x83\x01\x61\x61\x42\x01\x02");
    if (failures) {
        return 1;
    }
    printf("ok - qcbor deterministic encodings\n");
    return 0;
}
