/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>

#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/link.h>
#include <dyad/resbal.h>
#include <dyad/dev.h>

static uint8_t sim_node = 0;
static bool sim_peer = true;
static uint8_t sim_psram_n1[64 * 1024];
static uint32_t sim_n1_used = 0;
static uint32_t sim_n1_free = sizeof(sim_psram_n1);
static uint8_t sim_cpu_load0 = 10, sim_cpu_load1 = 10;
static ktime_t sim_time;
ktime_t ktime_get_us(void) { return sim_time; }
static bool sim_throttled = false;
static int16_t sim_temp_c10 = 400;
static struct dyad_res_snapshot sim_peer_snap;

uint8_t this_node(void) { return sim_node; }
bool peer_present(void) { return sim_peer; }
uint8_t node_role(void) { return sim_peer ? (sim_node ? DYAD_ROLE_SECONDARY : DYAD_ROLE_PRIMARY) : DYAD_ROLE_SINGLE; }
int cpu_id(void) { return 0; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) { }
uint32_t arch_cas32(volatile uint32_t *p, uint32_t e, uint32_t d) { uint32_t o = *p; if (o == e) *p = d; return o; }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }
uint32_t crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len) { (void)buf; (void)len; return crc; }
uint8_t sched_cpu_load(int core) { return core == 0 ? sim_cpu_load0 : sim_cpu_load1; }
int16_t thermal_read_c10(void) { return sim_temp_c10; }
int16_t thermal_last_c10(void) { return sim_temp_c10; }
bool thermal_throttled(void) { return sim_throttled; }

static uint8_t sim_int_n0[32 * 1024] __aligned(16);
static uint8_t sim_psram_n0[32 * 1024] __aligned(16);

int rpc_call(uint16_t op, const void *req, size_t req_len,
             void *resp, size_t resp_cap, size_t *resp_len, ktime_t timeout_us)
{
    (void)timeout_us;
    assert(req_len <= CONFIG_LINK_MAX_PAYLOAD - sizeof(struct rpc_hdr));
    if (op == RPC_MEM_INFO) {
        struct { uint32_t internal_free; uint32_t psram_free; } info = { 0, sim_n1_free };
        assert(resp && resp_cap >= sizeof(info));
        memcpy(resp, &info, sizeof(info));
        if (resp_len) *resp_len = sizeof(info);
        return 0;
    }
    if (op == RPC_MEM_ALLOC) {
        struct { uint32_t size; uint32_t flags; } rq;
        memcpy(&rq, req, sizeof(rq));
        if (rq.size > sim_n1_free) return -ENOMEM;
        uint32_t addr = 0x10000000u + sim_n1_used;
        sim_n1_used += rq.size;
        sim_n1_free -= rq.size;
        memcpy(resp, &addr, sizeof(addr));
        if (resp_len) *resp_len = sizeof(addr);
        return 0;
    }
    if (op == RPC_MEM_FREE) { sim_n1_used = 0; sim_n1_free = sizeof(sim_psram_n1); return 0; }
    if (op == RPC_MEM_READ) {
        uint32_t addr, len;
        memcpy(&addr, req, 4);
        memcpy(&len, (const uint8_t *)req + 4, 4);
        uint32_t off = addr - 0x10000000u;
        assert(off + len <= sizeof(sim_psram_n1));
        memcpy(resp, sim_psram_n1 + off, len);
        if (resp_len) *resp_len = len;
        return 0;
    }
    if (op == RPC_MEM_WRITE) {
        uint32_t addr, len;
        memcpy(&addr, req, 4);
        memcpy(&len, (const uint8_t *)req + 4, 4);
        assert(req_len == 8 + len);
        uint32_t off = addr - 0x10000000u;
        assert(off + len <= sizeof(sim_psram_n1));
        memcpy(sim_psram_n1 + off, (const uint8_t *)req + 8, len);
        if (resp_len) *resp_len = 0;
        return 0;
    }
    if (op == RPC_RES_STATUS) {
        assert(resp && resp_cap >= sizeof(sim_peer_snap));
        memcpy(resp, &sim_peer_snap, sizeof(sim_peer_snap));
        if (resp_len) *resp_len = sizeof(sim_peer_snap);
        return 0;
    }
    if (op == RPC_DSM_INV) return 0;
    return -ENOSYS;
}

static void test_string_and_printf(void)
{
    uint8_t src[128], dst[128];
    for (int i = 0; i < 128; i++) src[i] = (uint8_t)(i * 3 + 1);
    memset(dst, 0xaa, sizeof(dst));
    memcpy(dst, src, sizeof(src));
    assert(memcmp(src, dst, sizeof(src)) == 0);
    memmove(dst + 8, dst, 64);
    assert(memcmp(dst + 8, src, 64) == 0);
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "n%u:%04x:%s", 1u, 0x2a, "ok");
    assert(n == 10 && strcmp(buf, "n1:002a:ok") == 0);
    assert(snprintf(buf, sizeof(buf), "%.*s", 3, "abcdef") == 3 && strcmp(buf, "abc") == 0);
    assert(snprintf(buf, sizeof(buf), "%.4d:%.0d:%zu:%lld", 7, 0, (size_t)42, -9LL) == 11 &&
           strcmp(buf, "0007::42:-9") == 0);
    char *ep = NULL;
    assert(strtoul("0x", &ep, 0) == 0 && strcmp(ep, "0x") == 0);
    assert(strtoul("   ", &ep, 10) == 0 && strcmp(ep, "   ") == 0);
    assert(strtoul("10", &ep, 1) == 0 && strcmp(ep, "10") == 0);
    assert(strtoul("0x1a", &ep, 0) == 0x1au && *ep == '\0');
    assert(strtol("-", &ep, 10) == 0 && strcmp(ep, "-") == 0);
    assert(strtol("+", &ep, 10) == 0 && strcmp(ep, "+") == 0);
    long lmin = -(long)(~0UL >> 1) - 1;
    char lmin_s[32];
    snprintf(lmin_s, sizeof(lmin_s), "%ld", lmin);
    assert(strtol(lmin_s, &ep, 10) == lmin && *ep == '\0');
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    assert(snprintf(buf, sizeof(buf), "%100u", 1u) == 100);
#pragma GCC diagnostic pop
    assert(strspn("aaabbb", "a") == 3);
    assert(strcspn("hello/world", "/") == 5);
    printf("[PASS] word-aligned string/memmove/snprintf/strtoul/strtol\n");
}

static void test_heap_and_slab(void)
{
    heap_init();
    slab_init();
    heap_add_region(sim_int_n0, sizeof(sim_int_n0), MEM_INTERNAL | MEM_DMA | MEM_KERNEL);
    heap_add_region(sim_psram_n0, sizeof(sim_psram_n0), MEM_PSRAM | MEM_KERNEL);
    heap_add_region(sim_int_n0 + 64, (size_t)UINT32_MAX - 1u, MEM_INTERNAL);

    /* Slab classes 32, 64, 128, 256 */
    void *s1 = slab_alloc(32, MEM_ZERO);
    void *s2 = slab_alloc(64, MEM_ZERO);
    void *s3 = slab_alloc(128, MEM_ZERO);
    void *s4 = slab_alloc(256, MEM_ZERO);
    assert(s1 && s2 && s3 && s4);
    assert(slab_free(s1) == 0 && slab_free(s2) == 0 && slab_free(s3) == 0 && slab_free(s4) == 0);

    void *a = kmalloc(1024, MEM_INTERNAL | MEM_ZERO);
    void *b = kmalloc(2048, MEM_INTERNAL);
    assert(a && b && a != b);
    size_t free_mid = heap_free_bytes(MEM_INTERNAL);
    kfree(a);
    kfree(b);
    size_t free_after = heap_free_bytes(MEM_INTERNAL);
    assert(free_after > free_mid);
    assert(((uintptr_t)a & 15u) == 0 && ((uintptr_t)b & 15u) == 0);
    void *aligned = kmemalign(4096, 100, MEM_INTERNAL);
    assert(aligned && (uintptr_t)aligned % 4096 == 0);
    assert(kalloc_size(aligned) >= 100);
    kfree(aligned);
    uint8_t *small = kmalloc(16, MEM_INTERNAL);
    assert(small); memset(small, 0x42, 16);
    uint8_t *large = krealloc(small, 1024, MEM_INTERNAL);
    assert(large && large[15] == 0x42);
    kfree(large); kfree(large); kfree((void *)1);
    assert(!kmalloc(SIZE_MAX, MEM_INTERNAL));
    assert(!kmalloc(128, MEM_INTERNAL | MEM_PSRAM));
    assert(heap_free_bytes(MEM_INTERNAL) == free_after);
    printf("[PASS] slab (32..256B) + heap alloc/split/coalesce (%zu B free)\n", free_after);
}

static void test_vmem_split(void)
{
    heap_init();
    slab_init();
    heap_add_region(sim_psram_n0, sizeof(sim_psram_n0), MEM_PSRAM | MEM_KERNEL);
    sim_n1_used = 0;
    sim_n1_free = sizeof(sim_psram_n1);

    struct vmem_region r1;
    assert(vmem_alloc(40 * 1024, MEM_PSRAM, &r1) == 0);
    assert(r1.placement == VMEM_REMOTE && r1.nchunks == 1 && r1.chunks[0].node == 1);
    vmem_free(&r1);
    sim_n1_free = 32 * 1024;

    struct vmem_region r2;
    size_t total = 48 * 1024;
    assert(vmem_alloc(total, MEM_PSRAM, &r2) == 0);
    assert(r2.placement == VMEM_SPLIT && r2.nchunks == 2);

    uint8_t wbuf[8192], rbuf[8192];
    for (size_t i = 0; i < sizeof(wbuf); i++) wbuf[i] = (uint8_t)(i ^ 0x5a);
    size_t boundary = r2.chunks[0].size;
    assert(vmem_write(&r2, boundary - 128, wbuf, sizeof(wbuf)) == (int)sizeof(wbuf));
    memset(rbuf, 0, sizeof(rbuf));
    assert(vmem_read(&r2, boundary - 128, rbuf, sizeof(rbuf)) == (int)sizeof(rbuf));
    assert(memcmp(wbuf, rbuf, sizeof(rbuf)) == 0);
    assert(vmem_read(&r2, SIZE_MAX, rbuf, sizeof(rbuf)) == -EINVAL);
    vmem_free(&r2);
    printf("[PASS] vmem remote migration + cross-node split scatter/gather (%zu B)\n", total);
}

static void test_regions(void)
{
    heap_init(); slab_init();
    heap_add_region(sim_int_n0, sizeof(sim_int_n0), MEM_INTERNAL | MEM_DMA);
    sim_peer = false;
    int h = region_create(10, 4096, DYAD_REGION_INTERNAL);
    assert(h > 0);
    struct dyad_region_info info;
    assert(region_info(10, h, &info) == 0 && info.size == 4096 && info.node_bytes[0] == 4096);
    uint8_t data[16], out[16]; memset(data, 0x5c, sizeof(data));
    assert(region_write(10, h, 4080, data, sizeof(data)) == sizeof(data));
    assert(region_read(10, h, 4080, out, sizeof(out)) == sizeof(out) && !memcmp(data, out, sizeof(data)));
    assert(region_read(11, h, 4080, out, sizeof(out)) == -EBADF);
    assert(region_read(10, h, 4090, out, sizeof(out)) == -EINVAL);
    assert(region_destroy(10, h) == 0 && region_destroy(10, h) == -EBADF);
    int h2 = region_create(10, 512, DYAD_REGION_INTERNAL);
    assert(h2 > 0 && h2 != h && region_destroy(10, h2) == 0);
    sim_peer = true;
    puts("[PASS] process-owned region handles, placement, bounds, stale and foreign handles");
}

static void test_resbal(void)
{
    resbal_init();
    memset(&sim_peer_snap, 0, sizeof(sim_peer_snap));
    sim_peer_snap.node_id = 1;
    sim_peer_snap.cpu_load_avg = 10;
    sim_peer_snap.temp_c10 = 420;
    sim_peer_snap.accel_busy[RES_AES] = 0;
    resbal_update_peer(&sim_peer_snap);

    /* AES busy locally, idle on peer -> offload to node 1 */
    resbal_mark_busy(RES_AES);
    assert(resbal_pick_accel_node(RES_AES) == 1);
    resbal_mark_idle(RES_AES);
    assert(resbal_pick_accel_node(RES_AES) == 0);

    /* High CPU load locally -> offload CPU task to node 1 */
    sim_cpu_load0 = 85; sim_cpu_load1 = 80;
    assert(resbal_pick_cpu_node() == 1);
    sim_cpu_load0 = 15; sim_cpu_load1 = 10;
    assert(resbal_pick_cpu_node() == 0);

    /* Thermal throttle locally while peer is cooler -> offload to node 1 */
    sim_throttled = true; sim_temp_c10 = 880;
    assert(resbal_pick_cpu_node() == 1);
    sim_throttled = false; sim_temp_c10 = 400;
    assert(resbal_offload_count() == 0);
    resbal_record_offload();
    resbal_record_offload();
    resbal_record_offload();
    assert(resbal_offload_count() == 3);
    sim_time += 600000;
    assert(!resbal_peer_valid());
    sim_peer_snap.cpu_load_avg = 95;
    sim_cpu_load0 = 85; sim_cpu_load1 = 85;
    assert(resbal_pick_cpu_node() == 0 && resbal_peer_valid());

    /* Tighter CPU offload threshold when local is heavily loaded (>=75%) and peer is slightly lower */
    sim_peer_snap.cpu_load_avg = 65;
    sim_peer_snap.rng_ok = 1;
    resbal_update_peer(&sim_peer_snap);
    sim_cpu_load0 = 78; sim_cpu_load1 = 76;
    assert(resbal_pick_cpu_node() == 1);

    /* RNG offloading: degraded local -> healthy peer; busy local -> idle peer; degraded peer -> local */
    sim_peer_snap.accel_busy[RES_RNG] = 0;
    resbal_update_peer(&sim_peer_snap);
    assert(resbal_pick_rng_node(true) == 1);
    assert(resbal_pick_rng_node(false) == 0);
    resbal_mark_busy(RES_RNG);
    assert(resbal_pick_rng_node(false) == 1);
    resbal_mark_idle(RES_RNG);
    sim_peer_snap.rng_ok = 0;
    resbal_update_peer(&sim_peer_snap);
    assert(resbal_pick_rng_node(true) == 0);

    printf("[PASS] resbal accel/RNG/CPU/thermal cross-node offloading (offloads=%u)\n", resbal_offload_count());
}

static void test_dsm_and_crc(void)
{
    _Alignas(CONFIG_DSM_PAGE_SIZE) uint8_t page[CONFIG_DSM_PAGE_SIZE];
    dsm_init();
    assert(dsm_acquire(page, sizeof(page), DYAD_DSM_WRITE) == 0);
    uint32_t used = 0, tot = 0;
    dsm_stats(&used, &tot);
    assert(used == 1 && tot == CONFIG_DSM_CACHE_PAGES);
    assert(dsm_release(page, sizeof(page)) == 0);

    uint16_t c = crc16_ccitt(0xffff, "123456789", 9);
    assert(c == 0x29b1);
    printf("[PASS] local DSM bookkeeping + crc16_ccitt (0x%04x)\n", c);
}

static void test_all_device_classes(void)
{
    static const char *const devs[] = {
        "aes", "sha", "rsa", "hmac", "ds", "random", "urandom", "efuse",
        "gdma", "thermal", "power", "i2c_rtc", "led", "button", "uart0", "usb",
        "rtc", "timer", "ulp", "radio", "link", "tty",
        "uio/rmt", "uio/i2s0", "uio/i2s1", "uio/ledc", "uio/pcnt", "uio/twai",
        "uio/gdma", "uio/lcd_cam", "uio/sdmmc", "uio/i2c0", "uio/i2c1",
        "uio/uart1", "uio/uart2", "uio/systimer", "uio/wifi_mac", "uio/bt_bb"
    };
    struct dyad_res_snapshot snap;
    resbal_snapshot_local(&snap);
    assert(snap.node_id == 0);
    printf("[INFO] declared device names; no hardware exercised: (%zu classes accounted for)\n", sizeof(devs) / sizeof(devs[0]));
}

static void test_link_crc_integrity(void)
{
    uint8_t frame[sizeof(struct link_hdr) + 16];
    struct link_hdr *h = (struct link_hdr *)frame;
    memset(frame, 0, sizeof(frame));
    h->magic = LINK_MAGIC;
    h->type = LM_RPC_REQ;
    h->seq = 7;
    h->len = 16;
    for (int i = 0; i < 16; i++) frame[sizeof(*h) + i] = (uint8_t)(i + 1);
    h->crc16 = crc16_ccitt(0, frame, sizeof(frame));
    uint16_t saved = h->crc16;
    h->crc16 = 0;
    assert(crc16_ccitt(0, frame, sizeof(frame)) == saved);
    /* Corrupt 1 byte and verify detection */
    frame[sizeof(*h) + 3] ^= 0x01;
    assert(crc16_ccitt(0, frame, sizeof(frame)) != saved);

    /* Cross-check table-driven crc16_ccitt against bit-by-bit reference */
    uint8_t pat[257];
    uint16_t ref = 0xffffu;
    for (int i = 0; i < (int)sizeof(pat); i++) {
        pat[i] = (uint8_t)((i * 37 + 13) & 0xff);
        ref ^= (uint16_t)pat[i] << 8;
        for (int b = 0; b < 8; b++)
            ref = (ref & 0x8000u) ? (uint16_t)((ref << 1) ^ 0x1021u) : (uint16_t)(ref << 1);
    }
    assert(crc16_ccitt(0xffffu, pat, sizeof(pat)) == ref);

    /* Verify word-aligned backward overlapping memmove and memcmp */
    _Alignas(4) uint8_t mv[96], mv_ref[96];
    for (int i = 0; i < (int)sizeof(mv); i++) mv[i] = mv_ref[i] = (uint8_t)i;
    memmove(mv + 12, mv, 67);
    for (int i = 66; i >= 0; i--) mv_ref[i + 12] = mv_ref[i];
    assert(memcmp(mv, mv_ref, sizeof(mv)) == 0);
    mv_ref[53] ^= 1u;
    assert(memcmp(mv, mv_ref, sizeof(mv)) != 0);
    mv[53] ^= 1u;
    assert(memcmp(mv, mv_ref, sizeof(mv)) == 0);
    printf("[PASS] link_hdr framing + CRC16 table + aligned memmove/memcmp\n");
}

static void test_benchmarks(void)
{
    heap_init();
    slab_init();
    heap_add_region(sim_int_n0, sizeof(sim_int_n0), MEM_INTERNAL | MEM_DMA | MEM_KERNEL);
    const int iters = 2000;
    volatile uint32_t sink = 0;
    for (int i = 0; i < iters; i++) {
        void *p = slab_alloc(64, 0);
        assert(p != NULL);
        sink += (uint32_t)(uintptr_t)p;
        assert(slab_free(p) == 0);
    }
    for (int i = 0; i < iters; i++) {
        void *p = kmalloc(512, MEM_INTERNAL);
        assert(p != NULL);
        sink += (uint32_t)(uintptr_t)p;
        kfree(p);
    }
    (void)sink;
    printf("[PASS] slab (2000x 64B) & heap (2000x 512B) stress cycle\n");
}

int main(void)
{
    printf("=== dyad host emulation test suite (v%s) ===\n", DYAD_VERSION);
    test_string_and_printf();
    test_heap_and_slab();
    test_vmem_split();
    test_regions();
    test_resbal();
    test_dsm_and_crc();
    test_link_crc_integrity();
    test_benchmarks();
    test_all_device_classes();
    printf("=== ALL HOST EMULATION TESTS PASSED ===\n");
    return 0;
}
