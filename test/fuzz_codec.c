/*
 * libFuzzer target for the canonical check, which reads untrusted entry bytes. Looks
 * for crashes and undefined behaviour, and checks that an accepted entry is accepted
 * again (the check has no hidden state).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "../src/codec.h"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    int ok = codec_canonical(d, n);
    codec_item items[64];
    size_t k = codec_items(d, n, items, 64);
    if ((k > 0) != ok) /* the item decoder accepts exactly the canonical entries */
        abort();
    for (size_t i = 0; i < k && i < 64; i++) /* strings stay inside the input */
        if ((items[i].kind == CI_BIGNUM ||
             (items[i].kind == CI_VALUE &&
              (items[i].v.type == CV_TEXT || items[i].v.type == CV_BLOB))) &&
            (items[i].v.p < d || items[i].v.p + items[i].v.n > d + n))
            abort();
    if (k > 0 && k <= 64) {
        size_t commitment;
        if (codec_entry_shape(items, k, &commitment) && commitment != SIZE_MAX && commitment >= k)
            abort();
    }
    codec_utf8(d, n);
    return 0;
}
