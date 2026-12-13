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
    if (codec_canonical(d, n) && !codec_canonical(d, n))
        abort();
    codec_utf8(d, n);
    return 0;
}
