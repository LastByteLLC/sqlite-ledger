/*
 * Checks the vendored SHA-256 against NIST FIPS 180-4 test vectors.
 */
#include "sha-256.h"
#include <stdio.h>
#include <string.h>

static int check(const char *name, const void *msg, size_t len, const char *want_hex) {
    uint8_t hash[SIZE_OF_SHA_256_HASH];
    char got[2 * SIZE_OF_SHA_256_HASH + 1];
    calc_sha_256(hash, msg, len);
    for (size_t i = 0; i < sizeof hash; i++) {
        snprintf(got + 2 * i, 3, "%02x", hash[i]);
    }
    if (strcmp(got, want_hex) != 0) {
        fprintf(stderr, "FAIL sha256(%s)\n  got  %s\n  want %s\n", name, got, want_hex);
        return 1;
    }
    return 0;
}

int main(void) {
    static char million_a[1000000];
    memset(million_a, 'a', sizeof million_a);
    const char *two_block = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";

    int failures = 0;
    failures +=
        check("\"\"", "", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    failures +=
        check("abc", "abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    failures += check("448-bit", two_block, strlen(two_block),
                      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    failures += check("1M x a", million_a, sizeof million_a,
                      "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    if (failures) {
        return 1;
    }
    printf("ok - sha256 NIST vectors\n");
    return 0;
}
