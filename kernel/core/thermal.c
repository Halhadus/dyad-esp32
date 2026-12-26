/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/power.h>
#include <dyad/sched.h>
#include <dyad/sync.h>
#include <dyad/cap_sec_store.h>
#include <dyad/bus_proto.h>
#include "../arch/xtensa/regs.h"

#define SENS_SAR_PERI_CLK_GATE_CONF_REG (DR_SENS_BASE + 0x0104u)
#define EFUSE_RD_SYS_PART2_DATA0_REG    (DR_EFUSE_BASE + 0x0080u)

static spinlock_t thermal_lock = SPINLOCK_INIT;
static int16_t trips[3] = { CONFIG_TEMP_TRIP_WARN, CONFIG_TEMP_TRIP_THROT, CONFIG_TEMP_TRIP_CRIT };
static int16_t hyst_c10 = 50;
static int16_t cal_offset_c10 = 0;
static volatile int16_t last_c10 = 250;
static volatile int16_t pred_c10 = 250;
static volatile uint8_t pressure_pct = 0;
static volatile uint8_t accel_duty_pct = 100;
static volatile bool throttled = false;

void thermal_init(void)
{
    REG_SET_BIT(SENS_SAR_PERI_CLK_GATE_CONF_REG, BIT(29));
    REG_SET_BIT(SENS_SAR_TSENS_CTRL_REG, BIT(23) | BIT(22) | BIT(24));
    /* Read eFuse tsens delta calibration if present (9-bit signed magnitude) */
    uint32_t d0 = REG_READ(EFUSE_RD_SYS_PART2_DATA0_REG);
    uint32_t raw_delta = (d0 >> 14) & 0x1ffu;
    if (raw_delta != 0u && raw_delta != 0x1ffu) {
        int32_t mag = (int32_t)(raw_delta & 0xffu);
        cal_offset_c10 = (int16_t)((raw_delta & BIT(8)) ? -mag : mag);
    }
}

static int16_t thermal_sample_raw_c10_locked(bool *ok)
{
    REG_CLR_BIT(SENS_SAR_TSENS_CTRL_REG, BIT(24));
    memw();
    REG_SET_BIT(SENS_SAR_TSENS_CTRL_REG, BIT(24));
    bool ready = false;
    for (unsigned i = 0; i < 20000; i++) {
        if (REG_READ(SENS_SAR_TSENS_CTRL_REG) & BIT(8)) { ready = true; break; }
    }
    if (ok) *ok = ready;
    if (!ready) return last_c10;
    uint32_t raw = REG_READ(SENS_SAR_TSENS_CTRL_REG) & 0xffu;
    int32_t c10 = (int32_t)(raw * 4386u / 1000u) - 205 + cal_offset_c10;
    return (int16_t)c10;
}

int16_t thermal_read_c10(void)
{
    bool do_panic = false, do_throt = false, do_unthrot = false;
    static bool thermal_emergency = false;
    bool ok = false;
    uint32_t irq = spin_lock_irqsave(&thermal_lock);
    int16_t prev = last_c10;
    int16_t c10 = thermal_sample_raw_c10_locked(&ok);
    if (ok) {
        last_c10 = c10;
        int32_t roc = thermal_roc_c10_s(prev, c10, 1000u);
        pred_c10 = (int16_t)((int32_t)c10 + (roc * 3) / 10);
        struct dyad_thermal_zone tz = {
            .trip_warn_c10 = trips[0],
            .trip_crit_c10 = trips[1],
            .hyst_c10 = hyst_c10,
            .throttled = throttled ? 1u : 0u,
            .emergency = thermal_emergency ? 1u : 0u,
            .accel_duty_pct = accel_duty_pct
        };
        int zrc = thermal_zone_update(&tz, c10);
        thermal_emergency = (tz.emergency != 0u);
        accel_duty_pct = (uint8_t)(tz.accel_duty_pct ? tz.accel_duty_pct : 100u);
        if (c10 >= trips[2]) do_panic = true;
        else if (zrc == 2 && !throttled) { throttled = true; do_throt = true; }
        else if (c10 >= trips[1] && !throttled) { throttled = true; do_throt = true; }
        else if (c10 < trips[1] - hyst_c10 && throttled) { throttled = false; do_unthrot = true; }
        if (c10 <= trips[0]) pressure_pct = 0;
        else if (c10 >= trips[1]) pressure_pct = 100;
        else pressure_pct = (uint8_t)(((c10 - trips[0]) * 100) / MAX(1, trips[1] - trips[0]));
    }
    uint8_t pp = pressure_pct;
    spin_unlock_irqrestore(&thermal_lock, irq);
    sched_thermal_pressure(pp);
    int frac = c10 < 0 ? -(c10 % 10) : (c10 % 10);
    if (do_panic) panic("thermal critical: %d.%d C", c10 / 10, frac);
    if (do_throt) {
        extern int hwev_emit(uint32_t src_id, uint32_t data);
        power_set_cpu_mhz(80);
        (void)hwev_emit(2u /* HWEV_SRC_THERMAL */, (uint32_t)((uint16_t)c10 | (1u << 16)));
        klog_warn("thermal", "throttle engaged at %d.%d C (pred=%d.%d C accel=%u%%)",
                c10 / 10, frac, pred_c10 / 10, (pred_c10 < 0 ? -pred_c10 : pred_c10) % 10,
                (unsigned)accel_duty_pct);
    } else if (do_unthrot) {
        extern int hwev_emit(uint32_t src_id, uint32_t data);
        irq = spin_lock_irqsave(&thermal_lock);
        accel_duty_pct = 100u;
        spin_unlock_irqrestore(&thermal_lock, irq);
        (void)hwev_emit(2u /* HWEV_SRC_THERMAL */, (uint32_t)(uint16_t)c10);
        klog_info("thermal", "throttle released at %d.%d C", c10 / 10, frac);
    }
    return c10;
}

int16_t thermal_last_c10(void) { return last_c10; }
int16_t thermal_predicted_c10(void) { return pred_c10; }
uint8_t thermal_pressure_pct(void) { return pressure_pct; }
uint8_t thermal_accel_duty_pct(void) { return accel_duty_pct; }
bool thermal_throttled(void) { return throttled; }

void thermal_set_hysteresis(int16_t h_c10)
{
    if (h_c10 >= 10 && h_c10 <= 200) hyst_c10 = h_c10;
}

int thermal_get(struct dyad_thermal *t)
{
    if (!t) return -EINVAL;
    int16_t local = thermal_read_c10();
    uint32_t irq = spin_lock_irqsave(&thermal_lock);
    t->temp_c10 = local;
    t->pred_c10 = pred_c10;
    for (int i = 0; i < 3; i++) t->trip_c10[i] = trips[i];
    t->hyst_c10 = hyst_c10;
    t->throttle = throttled ? 1 : 0;
    t->pressure_pct = pressure_pct;
    spin_unlock_irqrestore(&thermal_lock, irq);
    return 0;
}

int thermal_set_trips(const struct dyad_thermal *t)
{
    if (!t) return -EINVAL;
    if (t->trip_c10[0] < 0 || t->trip_c10[0] > t->trip_c10[1] ||
        t->trip_c10[1] > t->trip_c10[2] || t->trip_c10[2] > 1250)
        return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&thermal_lock);
    for (int i = 0; i < 3; i++) trips[i] = t->trip_c10[i];
    if (t->hyst_c10 >= 10 && t->hyst_c10 <= 200) hyst_c10 = t->hyst_c10;
    spin_unlock_irqrestore(&thermal_lock, irq);
    return 0;
}

XIP_TEXT int thermal_format(char *buf, size_t n)
{
    int16_t c = last_c10, p = pred_c10;
    return snprintf(buf, n,
        "temp=%d.%dC pred=%d.%dC cal_off=%d.%dC trips=[%d,%d,%d]C hyst=%d.%dC throttle=%u pressure=%u%%\n",
        c / 10, (c < 0 ? -c : c) % 10,
        p / 10, (p < 0 ? -p : p) % 10,
        cal_offset_c10 / 10, (cal_offset_c10 < 0 ? -cal_offset_c10 : cal_offset_c10) % 10,
        trips[0] / 10, trips[1] / 10, trips[2] / 10,
        hyst_c10 / 10, hyst_c10 % 10,
        throttled ? 1u : 0u, (unsigned)pressure_pct);
}
