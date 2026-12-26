/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_WIFI_BLE_ABI_H
#define DYAD_WIFI_BLE_ABI_H

#include <dyad/kernel.h>

#define WL_ABI_VERSION 1u

#define WL_CAP_STA         BIT(0)
#define WL_CAP_AP          BIT(1)
#define WL_CAP_MONITOR     BIT(2)
#define WL_CAP_SCAN        BIT(3)
#define WL_CAP_BLE_ADV     BIT(4)
#define WL_CAP_BLE_SCAN    BIT(5)
#define WL_CAP_BLE_CONN    BIT(6)
#define WL_CAP_MODEM_SLEEP BIT(7)

enum wifi_role { WIFI_ROLE_OFF = 0, WIFI_ROLE_STA, WIFI_ROLE_AP, WIFI_ROLE_MONITOR };
enum ble_role  { BLE_ROLE_OFF  = 0, BLE_ROLE_ADV, BLE_ROLE_SCAN, BLE_ROLE_CONN };
enum rf_sleep  { RF_AWAKE = 0, RF_MODEM_SLEEP = 1, RF_DEEP_SLEEP = 2 };

struct wifi_scan_entry {
    uint8_t  bssid[6];
    uint8_t  channel;
    int8_t   rssi;
    char     ssid[33];
};

struct ble_hci_pkt {
    uint8_t  type;   /* 1=CMD, 2=ACL, 4=EVT */
    uint16_t len;
    uint8_t  data[64];
};

struct wireless_ext_ops {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t caps;
    int  (*init)(void);
    void (*deinit)(void);
    int  (*wifi_set_role)(enum wifi_role role, uint8_t ch);
    int  (*wifi_scan)(struct wifi_scan_entry *out, int max_out);
    int  (*wifi_connect)(const char *ssid, const char *pass);
    int  (*ble_set_role)(enum ble_role role);
    int  (*ble_hci_tx)(const struct ble_hci_pkt *pkt);
    int  (*ble_hci_rx)(struct ble_hci_pkt *out);
    int  (*set_modem_sleep)(enum rf_sleep mode);
};

void wl_init(void);
int  wl_register_ops(const struct wireless_ext_ops *ops);
int  wl_unregister_ops_sync(void);
void wl_unregister_ops(void);
uint32_t wl_get_caps(void);
enum wifi_role wl_get_wifi_role(void);
enum ble_role  wl_get_ble_role(void);
enum rf_sleep  wl_get_modem_sleep(void);
bool wl_is_rf_active(void);
int  wl_wifi_set_role(enum wifi_role role, uint8_t ch);
int  wl_wifi_scan(struct wifi_scan_entry *out, int max_out);
int  wl_wifi_connect(const char *ssid, const char *pass);
int  wl_ble_set_role(enum ble_role role);
int  wl_ble_hci_send(const struct ble_hci_pkt *pkt);
int  wl_ble_hci_recv(struct ble_hci_pkt *out);
int  wl_set_modem_sleep(enum rf_sleep mode);
int  wl_coex_arbitrate(bool wifi_busy, bool ble_busy);

#endif
