// SPDX-License-Identifier: GPL-3.0-or-later
/* Host-only model. Check ordering and status propagation, not cryptography. */
static unsigned hashed, maps, verify_calls;
static int mode;
enum { OK, REJECT, WRONG_DIGEST, MAP_FAIL, BAD_KEYS };
int uart_tx_one_char(uint8_t c) { (void)c; return 0; }
void uart_tx_flush(uint8_t i) { (void)i; }
void software_reset(void) { assert(0); }
int esp_rom_spiflash_read(uint32_t a, uint32_t *p, int32_t len) {
    assert(len >= 0 && a + len <= sizeof flash);
    memcpy(p, (uint8_t *)flash + a, len);
    return 0;
}
void ets_sha_enable(void) {}
void ets_sha_disable(void) {}
int ets_sha_init(struct rom_sha *s, uint32_t t) { hashed=0; return 0; }
int ets_sha_starts(struct rom_sha *s, uint16_t v) { return 0; }
void ets_sha_update(struct rom_sha *s, const uint8_t *p, uint32_t len, bool update) {
    assert(update); hashed += len;
}
int ets_sha_finish(struct rom_sha *s, uint8_t *d) { memset(d, 0x55, 32); return 0; }
int ets_secure_boot_read_key_digests(struct rom_trust *k) { return mode==BAD_KEYS; }
uint32_t ets_secure_boot_verify_signature(const void *p, const uint8_t *d,
        const struct rom_trust *k, uint8_t *v) {
    assert(hashed == FLASH_PAGE && !k->allow_key_revoke && *(const uint8_t *)p==0xe7);
    verify_calls++;
    memcpy(v,d,32);
    if (mode==WRONG_DIGEST) v[31]^=1;
    return mode==REJECT ? 0 : SB_SUCCESS;
}
void ROM_Boot_Cache_Init(void) {}
uint32_t Cache_Disable_ICache(void) { return 2; }
uint32_t Cache_Disable_DCache(void) { return 3; }
void Cache_Enable_ICache(uint32_t a) { assert(a==2); }
void Cache_Enable_DCache(uint32_t a) { assert(a==3); }
void Cache_Enable_Default_ICache_Mode(void) {}
void Cache_Invalidate_ICache_All(void) {}
void Cache_Invalidate_DCache_All(void) {}
int Cache_Dbus_MMU_Set(uint32_t t,uint32_t v,uint32_t p,uint32_t size,uint32_t n,uint32_t f) {
    if (v==DROM) { assert(p==0 && n==0x0d); return 0; }
    assert(v==XIP_DRAM && size==64 && n==1 && verify_calls==1);
    maps++; return 0;
}
int Cache_Ibus_MMU_Set(uint32_t t,uint32_t v,uint32_t p,uint32_t size,uint32_t n,uint32_t f) {
    assert(v==XIP_IRAM && size==64 && n==1 && verify_calls==1);
    maps++; return mode==MAP_FAIL;
}
static void test_slot(uint32_t base, bool encrypted, int scenario) {
    mode=scenario; maps=verify_calls=0; gates[0]=gates[1]=7;
    uint8_t *im=(uint8_t *)flash+base;
    memset(im,0,FLASH_PAGE+SIGNATURE_SIZE);
    struct esp_image_header h={.magic=0xe9,.segment_count=4,.entry_addr=0x40378000};
    h.extended[15]=1;
    memcpy(im,&h,sizeof h);
    struct esp_seg_header segs[]={
        {XIP_DRAM+32,4}, {XIP_IRAM+44,4}, {h.entry_addr,4}, {0,FLASH_PAGE-68-48}
    };
    unsigned pos=sizeof h;
    for (int i=0;i<4;i++) {
        memcpy(im+pos,&segs[i],8);
        pos+=8+segs[i].data_len;
    }
    assert(pos==FLASH_PAGE-48);
    im[FLASH_PAGE-33]=0xef;
    im[FLASH_PAGE]=0xe7;
    uint32_t entry=0;
    int rc=load_slot(base,encrypted,true,&entry);
    assert((rc==0)==(scenario==OK));
    assert(maps==((scenario==OK || scenario==MAP_FAIL)?2u:0u));
    if (rc==0) assert(entry==h.entry_addr && gates[0]==4 && gates[1]==4);
    if (scenario==MAP_FAIL && encrypted) assert(gates[0]==6);
    if (scenario==OK) {
        im[FLASH_PAGE-33]^=1;
        verify_calls=maps=0;
        assert(load_slot(base,encrypted,true,&entry)!=0 && !maps && !verify_calls);
    }
}
int main(void) {
    for(int enc=0;enc<2;enc++)
        for(int mode=OK;mode<=BAD_KEYS;mode++) {
            test_slot(KERNEL_ADDR,enc,mode);
        }
    puts("[PASS] stage0 host model: single kernel, both read paths, checksum, trust, signature, digest and MMU errors");
}
