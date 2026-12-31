/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_GDMA_H
#define DYAD_GDMA_H

#include <dyad/kernel.h>

#define GDMA_MAX_CH       5
#define GDMA_MAX_CHUNK    4064u
#define GDMA_MAX_DESCS    16
#define GDMA_MAX_TRANSFER (GDMA_MAX_DESCS * GDMA_MAX_CHUNK)
#define GDMA_BOUNCE_MAX   2048u
#define GDMA_ASYNC_QMAX   8

/* ESP32-S3 GDMA peripheral trigger IDs */
#define GDMA_PERI_SPI2    0u
#define GDMA_PERI_SPI3    1u
#define GDMA_PERI_UHCI0   2u
#define GDMA_PERI_I2S0    3u
#define GDMA_PERI_I2S1    4u
#define GDMA_PERI_LCDCAM  5u
#define GDMA_PERI_AES     6u
#define GDMA_PERI_SHA     7u
#define GDMA_PERI_ADC     8u
#define GDMA_PERI_RMT     9u

enum gdma_dir {
    GDMA_DIR_RX = 0,  /* Peripheral -> Memory */
    GDMA_DIR_TX = 1,  /* Memory -> Peripheral */
};

struct gdma_sg_item {
    void  *buf;
    size_t len;
};

struct gdma_stats {
    uint32_t tx_alloc_mask;
    uint32_t rx_alloc_mask;
    uint32_t periph_tx_mask;
    uint32_t periph_rx_mask;
    uint32_t sram_bytes;
    uint32_t psram_bytes;
    uint32_t psram2psram_bytes;
    uint32_t periph_bytes;
    uint32_t cpu_fallback_bytes;
    uint32_t bounce_ops;
    uint32_t async_submitted;
    uint32_t async_completed;
    uint32_t async_canceled;
    uint32_t async_sync_fallbacks;
    uint32_t irqs;
    uint32_t timeouts;
    uint32_t errors;
    uint32_t ch_tx_bytes[GDMA_MAX_CH];
    uint32_t ch_rx_bytes[GDMA_MAX_CH];
    bool     sram_ready;
    bool     psram_ready;
    bool     psram2psram_ready;
    uint8_t  m2m_trig_id;
    uint8_t  irq_channels;
};

typedef void (*gdma_done_cb_t)(int ch, enum gdma_dir dir, int status, void *arg);

int  gdma_alloc_channel(void);             /* paired TX+RX channel */
void gdma_free_channel(int ch);
void gdma_release_rgroup(int rg);
int  gdma_alloc_tx(void);                  /* independent TX channel */
int  gdma_alloc_tx_prio(uint8_t prio);     /* priority-aware TX channel */
void gdma_free_tx(int ch);
int  gdma_alloc_rx(void);                  /* independent RX channel */
int  gdma_alloc_rx_prio(uint8_t prio);     /* priority-aware RX channel */
void gdma_free_rx(int ch);
int  gdma_set_priority(int ch, enum gdma_dir dir, uint8_t prio);
int  gdma_set_callback(int ch, enum gdma_dir dir, gdma_done_cb_t cb, void *arg);
uint32_t gdma_active_count(void);

bool gdma_can_use(const void *dst, const void *src, size_t len);
bool gdma_addr_dma_ok(const void *p, size_t len);
int  gdma_memcpy(void *dst, const void *src, size_t len);
int  gdma_memcpy_async(void *dst, const void *src, size_t len, gdma_done_cb_t cb, void *arg);
int  gdma_async_wait(int req_id, ktime_t timeout_us);
int  gdma_async_cancel(int req_id);
int  gdma_async_step(void);
int  gdma_wait_fence(int ch, enum gdma_dir dir, ktime_t timeout_us);
int  gdma_cancel(int ch, enum gdma_dir dir);

int  gdma_periph_start(int ch, uint32_t peri_id, void *rx_buf, size_t rx_len,
                       const void *tx_buf, size_t tx_len);
int  gdma_periph_start_sg(int ch, enum gdma_dir dir, uint32_t peri_id,
                          const struct gdma_sg_item *items, int count, bool cyclic);
int  gdma_periph_wait(int ch, bool wait_rx, bool wait_tx);
int  gdma_periph_stop(int ch, enum gdma_dir dir);

void *gdma_alloc_bounce(size_t len);
void  gdma_free_bounce(void *ptr);
void  gdma_get_stats(struct gdma_stats *out);
int   gdma_format_stats(char *buf, size_t n);

#endif
