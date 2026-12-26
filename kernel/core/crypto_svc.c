/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Crypto service: key object manager with non-exportable keys & zeroization audit,
 * SHA-256 conditioned forward-secret CSPRNG entropy pool, RTC-retained anti-rollback, KAT vectors. */
#include <dyad/kernel.h>
#include <dyad/crypto_svc.h>
#include <dyad/sync.h>

#define CSVC_KEY_MAX 8
#define CSVC_KEY_LEN 32

struct key_slot {
    uint8_t  used;
    uint8_t  len;
    int16_t  owner_pid;
    uint32_t flags;
    uint8_t  bytes[CSVC_KEY_LEN];
};

static struct key_slot g_keys[CSVC_KEY_MAX];
static uint32_t g_zeroized = 0;
static uint8_t  g_ent_pool[32];
static uint32_t g_ent_samples = 0;
static uint32_t g_ent_ctr = 0;
#ifndef HOST_TEST
static uint32_t __attribute__((section(".rtc_noinit"))) g_min_fw_ver_rtc;
static uint32_t __attribute__((section(".rtc_noinit"))) g_min_fw_magic;
extern int sha256_digest(const void *data, size_t len, uint8_t out[32]);
#define CSVC_VER_MAGIC 0x41524231u /* "ARB1" */
#else
static uint32_t g_min_fw_ver_rtc = 1u;
/* Compact FIPS 180-4 SHA-256 for host-side verification of CSPRNG ratchet */
static inline uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static int sha256_digest(const void *data, size_t len, uint8_t out[32])
{
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    const uint8_t *msg = data;
    uint8_t blk[128];
    if (len > 119u) return -EINVAL;
    memset(blk, 0, sizeof(blk));
    memcpy(blk, msg, len);
    blk[len] = 0x80u;
    size_t nblk = (len + 9u <= 64u) ? 1u : 2u;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++)
        blk[nblk * 64u - 1u - (size_t)i] = (uint8_t)(bits >> (i * 8));
    for (size_t b = 0; b < nblk; b++) {
        uint32_t w[64];
        const uint8_t *p = blk + b * 64u;
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i-15],7)^rotr32(w[i-15],18)^(w[i-15]>>3);
            uint32_t s1 = rotr32(w[i-2],17)^rotr32(w[i-2],19)^(w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],ff=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr32(e,6)^rotr32(e,11)^rotr32(e,25);
            uint32_t ch = (e & ff) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr32(a,2)^rotr32(a,13)^rotr32(a,22);
            uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=ff; ff=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=ff; h[6]+=g; h[7]+=hh;
    }
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(h[i]>>24); out[i*4+1] = (uint8_t)(h[i]>>16);
        out[i*4+2] = (uint8_t)(h[i]>>8);  out[i*4+3] = (uint8_t)(h[i]);
    }
    return 0;
}
#endif

static spinlock_t g_csvc_lock = SPINLOCK_INIT;

#ifndef HOST_TEST
static struct mutex g_ent_mutex;
static bool g_ent_mutex_init = false;
#endif

void csvc_init(void)
{
    memset(g_keys, 0, sizeof(g_keys));
    memset(g_ent_pool, 0, sizeof(g_ent_pool));
    g_zeroized = 0;
    g_ent_samples = 0;
    g_ent_ctr = 0;
#ifndef HOST_TEST
    mutex_init(&g_ent_mutex);
    g_ent_mutex_init = true;
    extern uint32_t efuse_get_secure_ver(void);
    uint32_t hw_min = efuse_get_secure_ver();
    if (g_min_fw_magic != CSVC_VER_MAGIC || g_min_fw_ver_rtc == 0u) {
        g_min_fw_ver_rtc = hw_min > 1u ? hw_min : 1u;
        g_min_fw_magic = CSVC_VER_MAGIC;
    } else if (hw_min > g_min_fw_ver_rtc) {
        g_min_fw_ver_rtc = hw_min;
    }
#else
    g_min_fw_ver_rtc = 1u;
#endif
}

int csvc_key_import(int owner_pid, const uint8_t *key, size_t len, uint32_t flags)
{
    if (!key || len == 0 || len > CSVC_KEY_LEN) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    for (int i = 0; i < CSVC_KEY_MAX; i++) {
        if (!g_keys[i].used) {
            g_keys[i].used = 1;
            g_keys[i].len = (uint8_t)len;
            g_keys[i].owner_pid = (int16_t)owner_pid;
            g_keys[i].flags = flags;
            memcpy(g_keys[i].bytes, key, len);
            spin_unlock_irqrestore(&g_csvc_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_csvc_lock, f);
    return -ENOSPC;
}

int csvc_key_get(int key_id, int caller_pid, uint8_t *out, size_t cap, size_t *len_out)
{
    if (key_id < 0 || key_id >= CSVC_KEY_MAX || !out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    if (!g_keys[key_id].used) { spin_unlock_irqrestore(&g_csvc_lock, f); return -ENOENT; }
    if (g_keys[key_id].flags & CSVC_KEY_NON_EXPORTABLE) {
        spin_unlock_irqrestore(&g_csvc_lock, f);
        return -EACCES;
    }
    if (g_keys[key_id].owner_pid != caller_pid && caller_pid != 0) {
        spin_unlock_irqrestore(&g_csvc_lock, f);
        return -EPERM;
    }
    if (cap < g_keys[key_id].len) { spin_unlock_irqrestore(&g_csvc_lock, f); return -ERANGE; }
    memcpy(out, g_keys[key_id].bytes, g_keys[key_id].len);
    if (len_out) *len_out = g_keys[key_id].len;
    spin_unlock_irqrestore(&g_csvc_lock, f);
    return 0;
}

int csvc_key_destroy(int key_id, int caller_pid)
{
    if (key_id < 0 || key_id >= CSVC_KEY_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    if (!g_keys[key_id].used) { spin_unlock_irqrestore(&g_csvc_lock, f); return -ENOENT; }
    if (g_keys[key_id].owner_pid != caller_pid && caller_pid != 0) {
        spin_unlock_irqrestore(&g_csvc_lock, f);
        return -EPERM;
    }
    explicit_bzero(g_keys[key_id].bytes, sizeof(g_keys[key_id].bytes));
    g_keys[key_id].used = 0;
    g_keys[key_id].len = 0;
    g_keys[key_id].flags = 0;
    g_zeroized++;
    spin_unlock_irqrestore(&g_csvc_lock, f);
    return 0;
}

void csvc_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    for (int i = 0; i < CSVC_KEY_MAX; i++) {
        if (g_keys[i].used && g_keys[i].owner_pid == pid) {
            explicit_bzero(g_keys[i].bytes, sizeof(g_keys[i].bytes));
            g_keys[i].used = 0;
            g_keys[i].len = 0;
            g_keys[i].flags = 0;
            g_zeroized++;
        }
    }
    spin_unlock_irqrestore(&g_csvc_lock, f);
}

uint32_t csvc_zeroized_count(void) { return g_zeroized; }

#ifndef HOST_TEST
static void ent_lock_acquire(void)
{
    if (!g_ent_mutex_init) {
        mutex_init(&g_ent_mutex);
        g_ent_mutex_init = true;
    }
    mutex_lock(&g_ent_mutex);
}
static void ent_lock_release(void) { mutex_unlock(&g_ent_mutex); }
#else
static volatile uint32_t g_ent_serial = 0;
static void ent_lock_acquire(void)
{
    while (arch_xchg32(&g_ent_serial, 1u) != 0u) arch_cpu_relax();
}
static void ent_lock_release(void)
{
    __sync_synchronize();
    g_ent_serial = 0u;
}
#endif

int csvc_entropy_add(uint32_t word)
{
    uint8_t in[40], dig[32];
    ent_lock_acquire();
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    memcpy(in, g_ent_pool, 32u);
    uint32_t s = g_ent_samples + 1u;
    spin_unlock_irqrestore(&g_csvc_lock, f);

    memcpy(in + 32, &word, 4u);
    memcpy(in + 36, &s, 4u);
    int r = sha256_digest(in, sizeof(in), dig);
    if (r == 0) {
        f = spin_lock_irqsave(&g_csvc_lock);
        for (size_t i = 0; i < 32u; i++) g_ent_pool[i] ^= dig[i];
        g_ent_samples = s;
        spin_unlock_irqrestore(&g_csvc_lock, f);
    }
    ent_lock_release();
    explicit_bzero(in, sizeof(in));
    explicit_bzero(dig, sizeof(dig));
    return r;
}

bool csvc_entropy_ready(void)
{
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    bool ready = (g_ent_samples >= 4u) && (g_ent_ctr < UINT32_MAX);
    spin_unlock_irqrestore(&g_csvc_lock, f);
    return ready;
}

#define CSVC_ENT_MAX_EXTRACT 4096u

int csvc_entropy_extract(uint8_t *out, size_t len)
{
    if (!out || len == 0) return -EINVAL;
    if (len > CSVC_ENT_MAX_EXTRACT) return -E2BIG;
    ent_lock_acquire();
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    /* Require at least 4 x 32-bit samples (128 bits nominal input) before extraction */
    if (g_ent_samples < 4u) {
        spin_unlock_irqrestore(&g_csvc_lock, f);
        ent_lock_release();
        return -EAGAIN;
    }
    spin_unlock_irqrestore(&g_csvc_lock, f);

    size_t done = 0;
    while (done < len) {
        uint8_t in[37], dig[32];
        f = spin_lock_irqsave(&g_csvc_lock);
        if (g_ent_ctr == UINT32_MAX) {
            /* Force reseed before counter wraps and repeats input blocks */
            g_ent_samples = 0u;
            g_ent_ctr = 0u;
            spin_unlock_irqrestore(&g_csvc_lock, f);
            explicit_bzero(out, len);
            ent_lock_release();
            return -EAGAIN;
        }
        memcpy(in, g_ent_pool, 32u);
        uint32_t ctr = ++g_ent_ctr;
        spin_unlock_irqrestore(&g_csvc_lock, f);
        in[32] = 0x01u;
        memcpy(in + 33, &ctr, 4u);
        int r = sha256_digest(in, sizeof(in), dig);
        if (r < 0) {
            explicit_bzero(in, sizeof(in));
            explicit_bzero(out, len);
            ent_lock_release();
            return r;
        }
        size_t take = (len - done < 32u) ? (len - done) : 32u;
        memcpy(out + done, dig, take);
        done += take;

        /* Ratchet pool atomically; fail closed if ratchet hash fails */
        in[32] = 0x02u;
        r = sha256_digest(in, sizeof(in), dig);
        if (r < 0) {
            explicit_bzero(in, sizeof(in));
            explicit_bzero(dig, sizeof(dig));
            explicit_bzero(out, len);
            ent_lock_release();
            return r;
        }
        f = spin_lock_irqsave(&g_csvc_lock);
        memcpy(g_ent_pool, dig, 32u);
        spin_unlock_irqrestore(&g_csvc_lock, f);
        explicit_bzero(in, sizeof(in));
        explicit_bzero(dig, sizeof(dig));
    }
    ent_lock_release();
    return (int)len;
}

bool csvc_rollback_check(uint32_t candidate_ver) { return candidate_ver >= g_min_fw_ver_rtc; }
uint32_t csvc_rollback_version(void) { return g_min_fw_ver_rtc; }

int csvc_rollback_advance(uint32_t new_ver)
{
    uint32_t f = spin_lock_irqsave(&g_csvc_lock);
    if (new_ver < g_min_fw_ver_rtc) {
        spin_unlock_irqrestore(&g_csvc_lock, f);
        return -EINVAL;
    }
    g_min_fw_ver_rtc = new_ver;
#ifndef HOST_TEST
    g_min_fw_magic = CSVC_VER_MAGIC;
#endif
    spin_unlock_irqrestore(&g_csvc_lock, f);
    return 0;
}

int csvc_run_kat(void)
{
    /* FIPS 180-4 SHA-256("abc") known-answer vector */
    static const uint8_t expect[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t dig[32];
    int r = sha256_digest("abc", 3u, dig);
    if (r < 0) return r;
    if (memcmp(dig, expect, 32u) != 0) return -EIO;
    return 0;
}
