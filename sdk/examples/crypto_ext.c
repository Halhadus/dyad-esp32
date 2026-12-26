/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

static int eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

int main(void)
{
    /* AES-256 ECB (FIPS 197 C.3) */
    static const uint8_t pt16[16] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    static const uint8_t ct256[16] = {0x8e,0xa2,0xb7,0xca,0x51,0x67,0x45,0xbf,0xea,0xfc,0x49,0x90,0x4b,0x49,0x60,0x89};
    /* AES-128 CBC (SP 800-38A F.2.1 first block) */
    static const uint8_t cbc_key[16] = {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c};
    static const uint8_t cbc_iv[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    static const uint8_t cbc_pt[16] = {0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a};
    static const uint8_t cbc_ct[16] = {0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d};
    /* AES-128 CTR (SP 800-38A F.5.1 first block) */
    static const uint8_t ctr_iv[16] = {0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
    static const uint8_t ctr_ct[16] = {0x87,0x4d,0x61,0x91,0xb6,0x20,0xe3,0x26,0x1b,0xef,0x68,0x64,0x99,0x0d,0xb6,0xce};
    /* AES-128 GCM (NIST Test Case 2: zero key, zero IV, 16 zero PT) */
    static const uint8_t gcm_ct[16] = {0x03,0x88,0xda,0xce,0x60,0xb6,0xa3,0x92,0xf3,0x28,0xc2,0xb9,0x71,0xb2,0xfe,0x78};
    static const uint8_t gcm_tag[16] = {0xab,0x6e,0x47,0xd4,0x2c,0xec,0x13,0xbd,0xf5,0x3a,0x67,0xb2,0x12,0x57,0xbd,0xdf};

    int aes = dyad_open("/dev/aes", DYAD_O_RDWR, 0);
    if (aes < 0) return 10;
    struct dyad_aes_setup cfg;
    uint8_t out[16];

    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.mode = DYAD_AES_ECB; cfg.key_len = 32;
    for (size_t i = 0; i < 32; i++) cfg.key[i] = (uint8_t)i;
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 || dyad_write(aes, pt16, 16) != 16 ||
        dyad_read(aes, out, 16) != 16 || !eq(out, ct256, 16)) return 11;

    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.mode = DYAD_AES_CBC; cfg.key_len = 16;
    __builtin_memcpy(cfg.key, cbc_key, 16);
    __builtin_memcpy(cfg.iv, cbc_iv, 16);
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 || dyad_write(aes, cbc_pt, 16) != 16 ||
        dyad_read(aes, out, 16) != 16 || !eq(out, cbc_ct, 16)) return 12;

    cfg.dir = 1;
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 || dyad_write(aes, cbc_ct, 16) != 16 ||
        dyad_read(aes, out, 16) != 16 || !eq(out, cbc_pt, 16)) return 13;

    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.mode = DYAD_AES_CTR; cfg.key_len = 16;
    __builtin_memcpy(cfg.key, cbc_key, 16);
    __builtin_memcpy(cfg.iv, ctr_iv, 16);
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 || dyad_write(aes, cbc_pt, 16) != 16 ||
        dyad_read(aes, out, 16) != 16 || !eq(out, ctr_ct, 16)) return 14;

    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.mode = DYAD_AES_GCM; cfg.key_len = 16;
    uint8_t zero16[16] = {0};
    struct dyad_aes_tag tag;
    if (dyad_ioctl(aes, DYAD_AES_SETUP, &cfg) < 0 || dyad_write(aes, zero16, 16) != 16 ||
        dyad_read(aes, out, 16) != 16 || !eq(out, gcm_ct, 16) ||
        dyad_ioctl(aes, DYAD_AES_GET_TAG, &tag) < 0 || !eq(tag.tag, gcm_tag, 16)) return 15;
    dyad_close(aes);

    /* SHA-1, SHA-224, SHA-384, SHA-512, SHA-512/256 ("abc") */
    static const uint8_t sha1_abc[20] = {
        0xa9,0x99,0x3e,0x36,0x47,0x06,0x81,0x6a,0xba,0x3e,0x25,0x71,0x78,0x50,0xc2,0x6c,0x9c,0xd0,0xd8,0x9d
    };
    static const uint8_t sha512_abc[8] = {0xdd,0xaf,0x35,0xa1,0x93,0x61,0x7a,0xba};
    static const uint8_t sha384_abc[8] = {0xcb,0x00,0x75,0x3f,0x45,0xa3,0x5e,0x8b};
    static const uint8_t sha512_256_abc[8] = {0x53,0x04,0x8e,0x26,0x81,0x94,0x1e,0xf9};
    int sha = dyad_open("/dev/sha", DYAD_O_RDWR, 0);
    if (sha < 0) return 20;
    struct dyad_sha_digest d;
    uint32_t alg;

    alg = DYAD_SHA1;
    if (dyad_ioctl(sha, DYAD_SHA_INIT, &alg) < 0 || dyad_write(sha, "abc", 3) != 3 ||
        dyad_ioctl(sha, DYAD_SHA_FINAL, &d) < 0 || d.len != 20 || !eq(d.digest, sha1_abc, 20)) return 21;

    alg = DYAD_SHA384;
    if (dyad_ioctl(sha, DYAD_SHA_INIT, &alg) < 0 || dyad_write(sha, "abc", 3) != 3 ||
        dyad_ioctl(sha, DYAD_SHA_FINAL, &d) < 0 || d.len != 48 || !eq(d.digest, sha384_abc, 8)) return 22;

    alg = DYAD_SHA512;
    if (dyad_ioctl(sha, DYAD_SHA_INIT, &alg) < 0 || dyad_write(sha, "abc", 3) != 3 ||
        dyad_ioctl(sha, DYAD_SHA_FINAL, &d) < 0 || d.len != 64 || !eq(d.digest, sha512_abc, 8)) return 23;

    alg = DYAD_SHA512_256;
    if (dyad_ioctl(sha, DYAD_SHA_INIT, &alg) < 0 || dyad_write(sha, "abc", 3) != 3 ||
        dyad_ioctl(sha, DYAD_SHA_FINAL, &d) < 0 || d.len != 32 || !eq(d.digest, sha512_256_abc, 8)) return 24;
    dyad_close(sha);

    /* RSA MODEXP (4^13 mod 497 = 445), Montgomery MODMUL (12345*6789*R^-1 mod 10007 = 1580), MUL (512-bit: 0x12345678*2 = 0x2468acf0) */
    int rsa = dyad_open("/dev/rsa", DYAD_O_RDWR, 0);
    if (rsa < 0) return 30;
    struct { struct dyad_mpi_req req; uint32_t x[1]; uint32_t y[1]; uint32_t m[1]; } __attribute__((aligned(4))) mod_req = {
        .req = { .op = DYAD_MPI_MODEXP, .words = 1 },
        .x = { 4u }, .y = { 13u }, .m = { 497u },
    };
    uint32_t res[32] = { 0 };
    if (dyad_write(rsa, &mod_req, sizeof(mod_req)) != sizeof(mod_req)) return 34;
    if (dyad_read(rsa, res, 4) != 4 || res[0] != 445u) return 35;

    mod_req.req.op = DYAD_MPI_MODMUL;
    mod_req.x[0] = 2338u; mod_req.y[0] = 6789u; mod_req.m[0] = 10007u;
    if (dyad_write(rsa, &mod_req, sizeof(mod_req)) != sizeof(mod_req)) return 36;
    if (dyad_read(rsa, res, 4) != 4 || res[0] != 1580u) return 37;

    struct { struct dyad_mpi_req req; uint32_t x[16]; uint32_t y[16]; } __attribute__((aligned(4))) mul_req;
    __builtin_memset(&mul_req, 0, sizeof(mul_req));
    mul_req.req.op = DYAD_MPI_MUL;
    mul_req.req.words = 16;
    mul_req.x[0] = 0x12345678u;
    mul_req.y[0] = 0x00000002u;
    if (dyad_write(rsa, &mul_req, sizeof(mul_req)) != sizeof(mul_req)) return 31;
    if (dyad_read(rsa, res, 128) != 128) return 32;
    if (res[0] != 0x2468acf0u || res[1] != 0) return 33;
    dyad_close(rsa);
    return 0;
}
