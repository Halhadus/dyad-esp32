/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Versioned Wi-Fi/BLE driver ABI: STA/AP/Monitor/Scan, BLE ADV/SCAN/CONN/HCI, coexistence,
 * modem sleep. Validates ABI version/size, uses inflight refcount for safe unregister,
 * commits role/sleep state ONLY after backend returns success, and never fabricates RF frames. */
#include <dyad/kernel.h>
#include <dyad/wifi_ble_abi.h>
#include <dyad/sync.h>

#ifndef HOST_TEST
extern void adc2_set_wifi_active(bool active);
extern void rng_set_rf_active(bool active);
#endif

#include <dyad/time.h>

static const struct wireless_ext_ops *g_wl_ops = NULL;
static uint32_t g_wl_inflight = 0;
static uint32_t g_wl_gen = 1u;
static bool g_wl_initializing = false;
static bool g_wl_draining = false;
static enum wifi_role g_wifi_role = WIFI_ROLE_OFF;
static enum ble_role  g_ble_role  = BLE_ROLE_OFF;
static enum rf_sleep  g_rf_sleep  = RF_MODEM_SLEEP;
static uint8_t g_wifi_ch = 1;
static spinlock_t g_wl_lock = SPINLOCK_INIT;

static void sync_rf_arbitration(void)
{
#ifndef HOST_TEST
    bool active = (g_wifi_role != WIFI_ROLE_OFF) || (g_ble_role != BLE_ROLE_OFF);
    adc2_set_wifi_active(active);
    rng_set_rf_active(active);
#endif
}

static const struct wireless_ext_ops *wl_acquire(void)
{
    uint32_t f = spin_lock_irqsave(&g_wl_lock);
    if (!g_wl_ops || g_wl_draining || g_wl_initializing) {
        spin_unlock_irqrestore(&g_wl_lock, f);
        return NULL;
    }
    g_wl_inflight++;
    const struct wireless_ext_ops *ops = g_wl_ops;
    spin_unlock_irqrestore(&g_wl_lock, f);
    return ops;
}

static void wl_release(void)
{
    uint32_t f = spin_lock_irqsave(&g_wl_lock);
    if (g_wl_inflight > 0u) g_wl_inflight--;
    spin_unlock_irqrestore(&g_wl_lock, f);
}

void wl_init(void)
{
    g_wl_ops = NULL;
    g_wl_inflight = 0;
    g_wl_gen = 1u;
    g_wl_initializing = false;
    g_wl_draining = false;
    g_wifi_role = WIFI_ROLE_OFF;
    g_ble_role = BLE_ROLE_OFF;
    g_rf_sleep = RF_MODEM_SLEEP;
    g_wifi_ch = 1;
}

int wl_register_ops(const struct wireless_ext_ops *ops)
{
    if (!ops) return -EINVAL;
    if (ops->abi_version != WL_ABI_VERSION || ops->struct_size < sizeof(*ops))
        return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_wl_lock);
    if (g_wl_ops || g_wl_draining || g_wl_initializing) {
        spin_unlock_irqrestore(&g_wl_lock, f);
        return -EBUSY;
    }
    /* Reserve registration slot while ops->init runs outside spinlock */
    g_wl_initializing = true;
    spin_unlock_irqrestore(&g_wl_lock, f);
    if (ops->init) {
        int r = ops->init();
        if (r < 0) {
            f = spin_lock_irqsave(&g_wl_lock);
            g_wl_initializing = false;
            spin_unlock_irqrestore(&g_wl_lock, f);
            return r;
        }
    }
    f = spin_lock_irqsave(&g_wl_lock);
    g_wl_ops = ops;
    g_wl_gen++;
    if (g_wl_gen == 0u) g_wl_gen = 1u;
    g_wl_initializing = false;
    g_wl_draining = false;
    spin_unlock_irqrestore(&g_wl_lock, f);
    return 0;
}

int wl_unregister_ops_sync(void)
{
    const struct wireless_ext_ops *ops = NULL;
    uint32_t my_gen = 0;
    uint32_t f = spin_lock_irqsave(&g_wl_lock);
    if (g_wl_draining || g_wl_initializing) {
        spin_unlock_irqrestore(&g_wl_lock, f);
        return -EBUSY;
    }
    if (!g_wl_ops) { spin_unlock_irqrestore(&g_wl_lock, f); return -ENOENT; }
    g_wl_draining = true;
    ops = g_wl_ops;
    my_gen = g_wl_gen;
    spin_unlock_irqrestore(&g_wl_lock, f);

    /* Never invoke deinit() while inflight callbacks are still executing (bounded 50 ms drain) */
    ktime_t deadline = ktime_get_us() + 50000;
    for (;;) {
        f = spin_lock_irqsave(&g_wl_lock);
        uint32_t inf = g_wl_inflight;
        spin_unlock_irqrestore(&g_wl_lock, f);
        if (inf == 0u) break;
        if (ktime_get_us() >= deadline) {
            f = spin_lock_irqsave(&g_wl_lock);
            if (g_wl_gen == my_gen) g_wl_draining = false;
            spin_unlock_irqrestore(&g_wl_lock, f);
            return -ETIMEDOUT;
        }
        arch_cpu_relax();
    }
    if (ops && ops->deinit) ops->deinit();

    f = spin_lock_irqsave(&g_wl_lock);
    if (g_wl_gen == my_gen) {
        g_wl_ops = NULL;
        g_wl_draining = false;
        g_wifi_role = WIFI_ROLE_OFF;
        g_ble_role = BLE_ROLE_OFF;
        g_rf_sleep = RF_MODEM_SLEEP;
    }
    spin_unlock_irqrestore(&g_wl_lock, f);
    sync_rf_arbitration();
    return 0;
}

void wl_unregister_ops(void)
{
    int rc = wl_unregister_ops_sync();
    if (rc < 0 && rc != -ENOENT) {
#ifndef HOST_TEST
        klog(1, "wl", "unregister failed (%d); backend remains active", rc);
#endif
    }
}

uint32_t wl_get_caps(void)
{
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops) return 0u;
    uint32_t c = ops->caps;
    wl_release();
    return c;
}

enum wifi_role wl_get_wifi_role(void) { return g_wifi_role; }
enum ble_role  wl_get_ble_role(void)  { return g_ble_role; }
enum rf_sleep  wl_get_modem_sleep(void) { return g_rf_sleep; }
bool wl_is_rf_active(void) { return g_wifi_role != WIFI_ROLE_OFF || g_ble_role != BLE_ROLE_OFF; }

int wl_wifi_set_role(enum wifi_role role, uint8_t ch)
{
    if (role > WIFI_ROLE_MONITOR || ch < 1u || ch > 14u) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops) {
        if (role == WIFI_ROLE_OFF) {
            g_wifi_role = WIFI_ROLE_OFF;
            g_wifi_ch = ch;
            sync_rf_arbitration();
            return 0;
        }
        return -EOPNOTSUPP;
    }
    if (!ops->wifi_set_role) {
        wl_release();
        return role == WIFI_ROLE_OFF ? 0 : -EOPNOTSUPP;
    }
    /* Commit software state BEFORE releasing inflight ref to prevent unregister race */
    int rc = ops->wifi_set_role(role, ch);
    if (rc == 0) {
        uint32_t f = spin_lock_irqsave(&g_wl_lock);
        g_wifi_role = role;
        g_wifi_ch = ch;
        spin_unlock_irqrestore(&g_wl_lock, f);
        sync_rf_arbitration();
    }
    wl_release();
    return rc;
}

int wl_wifi_scan(struct wifi_scan_entry *out, int max_out)
{
    if (!out || max_out <= 0) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops || !ops->wifi_scan) {
        if (ops) wl_release();
        return -EOPNOTSUPP;
    }
    int rc = ops->wifi_scan(out, max_out);
    wl_release();
    return rc;
}

int wl_wifi_connect(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops || !ops->wifi_connect) {
        if (ops) wl_release();
        return -EOPNOTSUPP;
    }
    int rc = ops->wifi_connect(ssid, pass ? pass : "");
    wl_release();
    return rc;
}

int wl_ble_set_role(enum ble_role role)
{
    if (role > BLE_ROLE_CONN) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops) {
        if (role == BLE_ROLE_OFF) {
            uint32_t f = spin_lock_irqsave(&g_wl_lock);
            g_ble_role = BLE_ROLE_OFF;
            spin_unlock_irqrestore(&g_wl_lock, f);
            sync_rf_arbitration();
            return 0;
        }
        return -EOPNOTSUPP;
    }
    if (!ops->ble_set_role) {
        wl_release();
        return role == BLE_ROLE_OFF ? 0 : -EOPNOTSUPP;
    }
    int rc = ops->ble_set_role(role);
    if (rc == 0) {
        uint32_t f = spin_lock_irqsave(&g_wl_lock);
        g_ble_role = role;
        spin_unlock_irqrestore(&g_wl_lock, f);
        sync_rf_arbitration();
    }
    wl_release();
    return rc;
}

int wl_ble_hci_send(const struct ble_hci_pkt *pkt)
{
    if (!pkt || pkt->len > sizeof(pkt->data)) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops || !ops->ble_hci_tx) {
        if (ops) wl_release();
        return -EOPNOTSUPP;
    }
    int rc = ops->ble_hci_tx(pkt);
    wl_release();
    return rc;
}

int wl_ble_hci_recv(struct ble_hci_pkt *out)
{
    if (!out) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops || !ops->ble_hci_rx) {
        if (ops) wl_release();
        return -EOPNOTSUPP;
    }
    int rc = ops->ble_hci_rx(out);
    wl_release();
    return rc;
}

int wl_set_modem_sleep(enum rf_sleep mode)
{
    if (mode > RF_DEEP_SLEEP) return -EINVAL;
    const struct wireless_ext_ops *ops = wl_acquire();
    if (!ops || !ops->set_modem_sleep) {
        if (ops) wl_release();
        uint32_t f = spin_lock_irqsave(&g_wl_lock);
        g_rf_sleep = mode;
        spin_unlock_irqrestore(&g_wl_lock, f);
        return 0;
    }
    int rc = ops->set_modem_sleep(mode);
    if (rc == 0) {
        uint32_t f = spin_lock_irqsave(&g_wl_lock);
        g_rf_sleep = mode;
        spin_unlock_irqrestore(&g_wl_lock, f);
    }
    wl_release();
    return rc;
}

int wl_coex_arbitrate(bool wifi_busy, bool ble_busy)
{
    /* Returns winner: 0=none, 1=wifi, 2=ble (BLE gets priority on active connection) */
    if (!wifi_busy && !ble_busy) return 0;
    if (ble_busy && g_ble_role == BLE_ROLE_CONN) return 2;
    if (wifi_busy) return 1;
    return 2;
}
