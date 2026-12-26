/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

static int equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

int main(void)
{
    static const uint8_t plaintext[16] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    static const uint8_t ciphertext[16] = {0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a};
    static const uint8_t sha256_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    int aes = dyad_open("/dev/aes", DYAD_O_RDWR, 0);
    if (aes < 0) return 20;
    struct dyad_aes_setup cfg = { .mode = DYAD_AES_ECB, .key_len = 16 };
    for (size_t i = 0; i < 16; i++) cfg.key[i] = (uint8_t)i;
    uint8_t out[16];
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 ||
        dyad_write(aes, plaintext, sizeof(plaintext)) != sizeof(plaintext) ||
        dyad_read(aes, out, sizeof(out)) != sizeof(out) || !equal(out, ciphertext, sizeof(out))) return 21;
    cfg.dir = 1;
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 ||
        dyad_write(aes, ciphertext, sizeof(ciphertext)) != sizeof(ciphertext) ||
        dyad_read(aes, out, sizeof(out)) != sizeof(out) || !equal(out, plaintext, sizeof(out))) return 22;
    dyad_close(aes);

    int sha = dyad_open("/dev/sha", DYAD_O_RDWR, 0);
    if (sha < 0) return 23;
    uint32_t alg = DYAD_SHA256;
    struct dyad_sha_digest dig;
    if (dyad_ioctl(sha, DYAD_SHA_INIT, &alg) < 0 || dyad_write(sha, "abc", 3) != 3 ||
        dyad_ioctl(sha, DYAD_SHA_FINAL, &dig) < 0 || dig.len != 32 ||
        !equal(dig.digest, sha256_abc, 32)) return 24;
    dyad_close(sha);
    return 0;
}
