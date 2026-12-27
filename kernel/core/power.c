/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/power.h>
#include <dyad/sched.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/proc.h>
#include <dyad/rgroup.h>
#include <dyad/devmodel.h>
#include <dyad/irq.h>
#include "../arch/xtensa/regs.h"

extern void ets_update_cpu_frequency(uint32_t ticks_per_us);
extern uint32_t gdma_active_count(void);
extern uint8_t rom_chip_i2c_readReg(uint8_t block, uint8_t host_id, uint8_t reg_add);
extern void rom_chip_i2c_writeReg(uint8_t block, uint8_t host_id, uint8_t reg_add, uint8_t data);

#define RTC_CNTL_OPTIONS0_REG  (DR_RTCCNTL_BASE + 0x0000u)
#define RTC_CNTL_DATE_REG      (DR_RTCCNTL_BASE + 0x01fcu)
#define RTC_CNTL_BBPLL_PD_MASK (BIT(10) | BIT(8)) /* BBPLL_FORCE_PD | BBPLL_I2C_FORCE_PD */
#define RTC_CNTL_SLAVE_PD_MASK (0x3fu << 13)
#define RTC_CNTL_SLAVE_PD_SHF  13

#define I2C_MST_ANA_CONF0_REG       0x6000e040u
#define I2C_MST_BBPLL_STOP_HI       BIT(2)
#define I2C_MST_BBPLL_STOP_LO       BIT(3)
#define I2C_MST_BBPLL_CAL_DONE      BIT(24)
#define ANA_CONFIG_REG              0x6000e044u
#define ANA_CONFIG_BBPLL_PD_MASK    BIT(17)
#define RTC_CNTL_BB_I2C_FORCE_PD    BIT(6)
#define I2C_BBPLL                   0x66u
#define I2C_BBPLL_HOSTID            1u

#define I2C_DIG_REG                 0x6du
#define I2C_DIG_REG_HOSTID          1u
#define I2C_DIG_REG_EXT_RTC_DREG    4u
#define I2C_DIG_REG_EXT_DIG_DREG    6u
#define I2C_DIG_REG_XPD_REG         13u

#define EFUSE_RD_MAC_SPI_SYS_3_REG  (DR_EFUSE_BASE + 0x0050u)
#define EFUSE_RD_MAC_SPI_SYS_4_REG  (DR_EFUSE_BASE + 0x0054u)
#define EFUSE_RD_MAC_SPI_SYS_5_REG  (DR_EFUSE_BASE + 0x0058u)
#define EFUSE_RD_SYS_PART1_DATA4_REG (DR_EFUSE_BASE + 0x006cu)

#define V_RTC_MID_MUL10000          10181
#define V_DIG_MID_MUL10000          10841
#define K_RTC_MID_MUL10000          198
#define K_DIG_MID_MUL10000          211

/* Default PVT voltage bias codes; refined from eFuse calibration in power_init(). */
static uint32_t g_dig_dbias_pvt_240m = 28u;
static uint32_t g_rtc_dbias_pvt_240m = 28u;
static uint32_t g_dig_dbias_pvt_non_240m = 27u;
static uint32_t g_rtc_dbias_pvt_non_240m = 27u;

static void regi2c_write_mask_dev(uint8_t block, uint8_t host_id, uint8_t reg, uint8_t msb, uint8_t lsb, uint8_t val)
{
    uint8_t mask = (uint8_t)(((1u << (msb - lsb + 1u)) - 1u) << lsb);
    uint8_t cur = rom_chip_i2c_readReg(block, host_id, reg);
    cur = (uint8_t)((cur & ~mask) | (((uint8_t)val << lsb) & mask));
    rom_chip_i2c_writeReg(block, host_id, reg, cur);
}

static int32_t efuse_signed7(uint32_t v)
{
    return (v & BIT(6)) ? -(int32_t)(v & 0x3fu) : (int32_t)(v & 0x7fu);
}

static int32_t efuse_signed8(uint32_t v)
{
    return (v & BIT(7)) ? -(int32_t)(v & 0x7fu) : (int32_t)(v & 0xffu);
}

static void rtc_init_stored_dbias(void)
{
    /* Route internal RTC/DIG LDOs from EXT_RTC_DREG / EXT_DIG_DREG registers. */
    regi2c_write_mask_dev(I2C_DIG_REG, I2C_DIG_REG_HOSTID, I2C_DIG_REG_XPD_REG, 2, 2, 0);
    regi2c_write_mask_dev(I2C_DIG_REG, I2C_DIG_REG_HOSTID, I2C_DIG_REG_XPD_REG, 3, 3, 0);

    uint32_t sys3 = REG_READ(EFUSE_RD_MAC_SPI_SYS_3_REG);
    uint32_t sys4 = REG_READ(EFUSE_RD_MAC_SPI_SYS_4_REG);
    uint32_t sys5 = REG_READ(EFUSE_RD_MAC_SPI_SYS_5_REG);
    uint32_t p1d4 = REG_READ(EFUSE_RD_SYS_PART1_DATA4_REG);

    uint8_t blk_minor = (uint8_t)((sys3 >> 24) & 0x7u);
    uint8_t blk_major = (uint8_t)(p1d4 & 0x3u);
    bool pvt_ok = (blk_major <= 1u && blk_minor == 1u) ||
                  (blk_major > 1u) ||
                  (blk_major == 1u && blk_minor >= 2u);
    if (!pvt_ok) return;

    uint32_t dig_dbias = (sys5 >> 11) & 0x1fu;
    if (dig_dbias == 0u) return;

    int32_t k_rtc_ldo = efuse_signed7((sys4 >> 13) & 0x7fu);
    int32_t k_dig_ldo = efuse_signed7((sys4 >> 20) & 0x7fu);
    uint32_t v_rtc_raw = ((sys5 & 0x7u) << 5) | ((sys4 >> 27) & 0x1fu);
    uint32_t v_dig_raw = (sys5 >> 3) & 0xffu;
    int32_t v_rtc_b20 = efuse_signed8(v_rtc_raw);
    int32_t v_dig_b20 = efuse_signed8(v_dig_raw);

    int32_t v_rtc_20 = V_RTC_MID_MUL10000 + (v_rtc_b20 * 10000) / 500;
    int32_t v_dig_20 = V_DIG_MID_MUL10000 + (v_dig_b20 * 10000) / 500;
    int32_t k_rtc = K_RTC_MID_MUL10000 + k_rtc_ldo;
    int32_t k_dig = K_DIG_MID_MUL10000 + k_dig_ldo;

    uint32_t dig1v3 = 15u;
    for (dig1v3 = 15u; dig1v3 < 31u; dig1v3++) {
        int32_t v_dig = v_dig_20 + k_dig * ((int32_t)dig1v3 - 20);
        if (v_dig >= 13000) break;
    }

    uint32_t d240 = dig_dbias + 3u;
    if (d240 > dig1v3) d240 = dig1v3;
    uint32_t dnon = dig_dbias + 2u;
    if (dnon > dig1v3) dnon = dig1v3;

    int32_t v_dig_240 = v_dig_20 + k_dig * ((int32_t)d240 - 20);
    uint32_t r240 = 15u;
    for (r240 = 15u; r240 < 31u; r240++) {
        int32_t v_rtc = v_rtc_20 + k_rtc * ((int32_t)r240 - 20);
        if (v_rtc >= v_dig_240 - 250) break;
    }

    int32_t v_dig_non = v_dig_20 + k_dig * ((int32_t)dnon - 20);
    uint32_t rnon = 15u;
    for (rnon = 15u; rnon < 31u; rnon++) {
        int32_t v_rtc = v_rtc_20 + k_rtc * ((int32_t)rnon - 20);
        if (v_rtc >= v_dig_non - 250) break;
    }

    g_dig_dbias_pvt_240m = d240;
    g_rtc_dbias_pvt_240m = r240;
    g_dig_dbias_pvt_non_240m = dnon;
    g_rtc_dbias_pvt_non_240m = rnon;
}

static void rtc_apply_dbias_240m(bool enable_240m)
{
    uint32_t rtc_d = enable_240m ? g_rtc_dbias_pvt_240m : g_rtc_dbias_pvt_non_240m;
    uint32_t dig_d = enable_240m ? g_dig_dbias_pvt_240m : g_dig_dbias_pvt_non_240m;
    regi2c_write_mask_dev(I2C_DIG_REG, I2C_DIG_REG_HOSTID, I2C_DIG_REG_EXT_RTC_DREG, 4, 0, (uint8_t)rtc_d);
    regi2c_write_mask_dev(I2C_DIG_REG, I2C_DIG_REG_HOSTID, I2C_DIG_REG_EXT_DIG_DREG, 4, 0, (uint8_t)dig_d);
    udelay(40);
}

static void bbpll_i2c_write_mask(uint8_t reg, uint8_t msb, uint8_t lsb, uint8_t val)
{
    uint8_t mask = (uint8_t)(((1u << (msb - lsb + 1u)) - 1u) << lsb);
    uint8_t cur = rom_chip_i2c_readReg(I2C_BBPLL, I2C_BBPLL_HOSTID, reg);
    cur = (uint8_t)((cur & ~mask) | (((uint8_t)val << lsb) & mask));
    rom_chip_i2c_writeReg(I2C_BBPLL, I2C_BBPLL_HOSTID, reg, cur);
}

static int bbpll_configure_480m(void)
{
    REG_CLR_BIT(RTC_CNTL_OPTIONS0_REG, RTC_CNTL_BBPLL_PD_MASK | RTC_CNTL_BB_I2C_FORCE_PD);
    REG_CLR_BIT(ANA_CONFIG_REG, ANA_CONFIG_BBPLL_PD_MASK);
    memw();
    udelay(20);

    REG_SET_BIT(SYSTEM_CPU_PER_CONF_REG, BIT(2));
    REG_CLR_BIT(I2C_MST_ANA_CONF0_REG, I2C_MST_BBPLL_STOP_HI);
    REG_SET_BIT(I2C_MST_ANA_CONF0_REG, I2C_MST_BBPLL_STOP_LO);

    rom_chip_i2c_writeReg(I2C_BBPLL, I2C_BBPLL_HOSTID, 4, 0x6bu);
    rom_chip_i2c_writeReg(I2C_BBPLL, I2C_BBPLL_HOSTID, 2, (5u << 4) | 0u);
    rom_chip_i2c_writeReg(I2C_BBPLL, I2C_BBPLL_HOSTID, 3, 8u);
    bbpll_i2c_write_mask(5, 2, 0, 0);
    bbpll_i2c_write_mask(5, 6, 4, 0);
    rom_chip_i2c_writeReg(I2C_BBPLL, I2C_BBPLL_HOSTID, 6, (1u << 6) | (3u << 4) | 3u);
    bbpll_i2c_write_mask(9, 1, 0, 3);

    bool done = false;
    for (unsigned i = 0; i < 200000u; i++) {
        if (REG_READ(I2C_MST_ANA_CONF0_REG) & I2C_MST_BBPLL_CAL_DONE) {
            done = true;
            break;
        }
    }
    udelay(10);
    REG_CLR_BIT(I2C_MST_ANA_CONF0_REG, I2C_MST_BBPLL_STOP_LO);
    REG_SET_BIT(I2C_MST_ANA_CONF0_REG, I2C_MST_BBPLL_STOP_HI);
    memw();
    return done ? 0 : -ETIMEDOUT;
}
extern void uart0_reclock(uint32_t apb_hz);
extern void uart0_tx_flush(void);
extern void time_reprogram_tick(void);
extern void smp_request_ap_reclock(void);
extern unsigned smp_online_count(void);

static spinlock_t power_lock = SPINLOCK_INIT;
static volatile uint32_t cur_mhz = 80;
static uint32_t min_mhz = 80, max_mhz = 240;
static int governor = DYAD_GOV_ONDEMAND;
static uint32_t core_idle = 0;
static uint8_t low_load_streak = 0;
static uint8_t max_cstate = CSTATE_C1;
static volatile uint8_t last_cstate[CONFIG_MAX_CORES];
static volatile bool dvfs_dirty = false;

static uint32_t read_hw_cpu_mhz(void)
{
    uint32_t sysclk = REG_READ(SYSTEM_SYSCLK_CONF_REG);
    uint32_t src = (sysclk >> 10) & 3u;
    if (src == 0u) {
        uint32_t div = (sysclk & 0x3ffu) + 1u;
        return CONFIG_XTAL_FREQ_MHZ / div;
    }
    if (src == 1u) {
        uint32_t per = REG_READ(SYSTEM_CPU_PER_CONF_REG);
        uint32_t sel = per & 3u;
        if (sel == 2u) return 240u;
        if (sel == 1u) return 160u;
        return 80u;
    }
    return 17u; /* RC_FAST */
}

static uint32_t supported_floor(uint32_t mhz)
{
    return mhz >= 240 ? 240 : mhz >= 160 ? 160 : mhz >= 80 ? 80 : 40;
}

static uint32_t supported_ceil(uint32_t mhz)
{
    return mhz <= 40 ? 40 : mhz <= 80 ? 80 : mhz <= 160 ? 160 : 240;
}

static uint32_t step_down_mhz(uint32_t mhz)
{
    if (mhz > 160) return 160;
    if (mhz > 80) return 80;
    return 40;
}

static int set_frequency(uint32_t mhz)
{
    uint32_t prev_mhz = read_hw_cpu_mhz();
    mhz = supported_floor(MAX(min_mhz, MIN(mhz, max_mhz)));
    if (thermal_throttled() && mhz > 80) mhz = 80;
    if (mhz == prev_mhz) {
        cur_mhz = mhz;
        return (int)mhz;
    }
    uint32_t sysclk = REG_READ(SYSTEM_SYSCLK_CONF_REG);
    uint32_t src = (sysclk >> 10) & 3u;
    uint32_t prev_apb = power_get_apb_hz();
    uint32_t next_apb = (mhz <= 40u) ? 40000000u : 80000000u;
    bool parked = false;
    if (smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    uint32_t irq_flags = arch_irq_save();
    if (mhz > 40u && src != 1u) {
        int r = bbpll_configure_480m();
        if (r < 0) {
            arch_irq_restore(irq_flags);
            if (parked) smp_unpark_ap();
            return r;
        }
    }
    if (next_apb != prev_apb || mhz == 40) uart0_tx_flush();
    if (mhz == 40) {
        REG_SET_FIELD(SYSTEM_SYSCLK_CONF_REG, 3u << 10, 10, 0);
        REG_SET_FIELD(SYSTEM_SYSCLK_CONF_REG, 0x3ffu, 0, 0);
        memw();
        udelay(20);
        if (prev_mhz == 240u) rtc_apply_dbias_240m(false);
    } else {
        if (mhz > prev_mhz) {
            if (mhz == 240u) rtc_apply_dbias_240m(true);
            memw();
            udelay(40);
        }
        uint32_t sel = mhz == 240 ? 2u : mhz == 160 ? 1u : 0u;
        if (src == 1u) {
            /* Already running on PLL: update period divider directly without dropping to XTAL. */
            REG_SET_BIT(SYSTEM_CPU_PER_CONF_REG, BIT(2));
            REG_SET_FIELD(SYSTEM_CPU_PER_CONF_REG, 3u, 0, sel);
            memw();
            udelay(10);
        } else {
            REG_SET_BIT(SYSTEM_CPU_PER_CONF_REG, BIT(2));
            REG_SET_FIELD(SYSTEM_CPU_PER_CONF_REG, 3u, 0, sel);
            REG_SET_FIELD(SYSTEM_SYSCLK_CONF_REG, 0x3ffu, 0, 0);
            memw();
            udelay(40);
            REG_SET_FIELD(SYSTEM_SYSCLK_CONF_REG, 3u << 10, 10, 1);
            memw();
            udelay(10);
        }
        if (mhz < prev_mhz) {
            if (prev_mhz == 240u) rtc_apply_dbias_240m(false);
            memw();
        }
    }
    memw();
    cur_mhz = mhz;
    ets_update_cpu_frequency(mhz);
    time_reprogram_tick();
    if (next_apb != prev_apb) uart0_reclock(next_apb);
    arch_irq_restore(irq_flags);
    if (parked) {
        smp_unpark_ap();
        smp_request_ap_reclock();
    }
    return (int)mhz;
}

static uint32_t budget_mw = 0;
static uint32_t boost_until_ms = 0;
static uint32_t rtc_retain_mask = 0x3u;
static bool rtc_retain_fast = true;
static bool rtc_retain_slow = true;
static uint64_t freq_residency_us[4];
static uint64_t idle_residency_us[5];
static uint64_t sleep_entries = 0;
static ktime_t last_res_ts = 0;

static unsigned mhz_to_idx(uint32_t mhz)
{
    if (mhz >= 240u) return 3u;
    if (mhz >= 160u) return 2u;
    if (mhz >= 80u)  return 1u;
    return 0u;
}

static void account_residency_locked(void)
{
    ktime_t now = ktime_get_us();
    if (last_res_ts > 0 && now > last_res_ts) {
        uint64_t dt = (uint64_t)(now - last_res_ts);
        freq_residency_us[mhz_to_idx(cur_mhz)] += dt;
        uint8_t cs = (core_idle & 3u) == 3u ? CSTATE_C1 : CSTATE_C0;
        idle_residency_us[cs] += dt;
    }
    last_res_ts = now;
}

uint32_t power_estimate_mw(void)
{
    uint32_t mhz = cur_mhz ? cur_mhz : 80u;
    uint32_t load = ((uint32_t)sched_cpu_load(0) + sched_cpu_load(1)) / 2u;
    /* ESP32-S3 dual-core active estimate: ~25 mW base + frequency/load scaling */
    uint32_t base = (mhz == 240u) ? 140u : (mhz == 160u) ? 105u : (mhz == 80u) ? 70u : 45u;
    return 25u + (base * (30u + load * 70u / 100u)) / 100u;
}

static uint32_t compute_desired_locked(void)
{
    account_residency_locked();
    uint32_t desired = cur_mhz;
    uint64_t now_ms = ktime_get_ms();
    if (boost_until_ms && now_ms < (uint64_t)boost_until_ms) {
        desired = max_mhz;
    } else if (governor == PM_GOV_PERFORMANCE) {
        low_load_streak = 0;
        desired = max_mhz;
    } else if (governor == PM_GOV_POWERSAVE) {
        low_load_streak = 0;
        desired = min_mhz;
    } else if (governor == PM_GOV_USERSPACE) {
        desired = cur_mhz;
    } else if (governor == PM_GOV_CONSERVATIVE) {
        uint8_t peak = MAX(sched_cpu_load(0), sched_cpu_load(1));
        if (peak >= 75u) {
            low_load_streak = 0;
            desired = MIN(max_mhz, cur_mhz < 80u ? 80u : (cur_mhz < 160u ? 160u : 240u));
        } else if (peak <= 20u) {
            if (++low_load_streak >= 4u) {
                desired = MAX(min_mhz, step_down_mhz(cur_mhz));
                low_load_streak = 0;
            }
        } else {
            low_load_streak = 0;
        }
    } else if (governor == PM_GOV_LOADUTIL) {
        extern uint32_t rb_energy_select_mhz(uint8_t cpu_load, uint32_t budget_mw, uint32_t next_event_us);
        extern ktime_t sched_next_wake_us(void);
        uint8_t peak = MAX(sched_cpu_load(0), sched_cpu_load(1));
        ktime_t next_ev = sched_next_wake_us();
        uint32_t next_us = (next_ev > 0 && next_ev < 0x7fffffff) ? (uint32_t)next_ev : 0u;
        uint32_t eff_b = budget_mw;
        struct proc *cp = proc_current();
        if (cp) {
            uint32_t rg_b = rgroup_power_budget_mw(cp->rgroup_id);
            if (rg_b > 0 && (!eff_b || rg_b < eff_b)) eff_b = rg_b;
        }
        uint32_t target = rb_energy_select_mhz(peak, eff_b, next_us);
        /* Workload-aware break-even race-to-idle (shared dual-core clock domain):
         * scale by active fraction and apply a memory-bound speedup factor (3/4 efficiency) */
        if (target < max_mhz && next_us >= 4000u && peak >= 30u && (!eff_b || eff_b >= 220u)) {
            uint64_t t_win = (uint64_t)next_us;
            uint64_t t_active = (t_win * (uint64_t)peak) / 100ull;
            uint64_t cur_f = cur_mhz ? (uint64_t)cur_mhz : 80ull;
            uint64_t max_f = max_mhz ? (uint64_t)max_mhz : 240ull;
            uint64_t t_fast_ideal = (t_active * cur_f) / max_f;
            uint64_t t_fast = (t_fast_ideal * 4ull) / 3ull; /* ~75% freq scaling efficiency */
            if (t_fast < t_active) {
                /* ESP32-S3 approximate active/idle power (mW): 40MHz=55, 80MHz=95, 160MHz=170, 240MHz=240, light-idle=28 */
                uint64_t p_cur = (cur_f >= 240u) ? 240ull : (cur_f >= 160u ? 170ull : (cur_f >= 80u ? 95ull : 55ull));
                uint64_t p_max = (max_f >= 240u) ? 240ull : (max_f >= 160u ? 170ull : (max_f >= 80u ? 95ull : 55ull));
                uint64_t p_idle = 28ull;
                uint64_t e_trans_uj = 300ull; /* PLL + voltage rail settle cost */
                uint64_t e_fast = p_max * t_fast + p_idle * (t_win - t_fast) + e_trans_uj * 1000ull;
                uint64_t e_norm = p_cur * t_active + p_idle * (t_win - t_active);
                if (e_fast < e_norm)
                    target = max_mhz;
            }
        }
        if (target < min_mhz) target = min_mhz;
        if (target > max_mhz) target = max_mhz;
        desired = supported_ceil(target);
    } else {
        /* ONDEMAND */
        bool all_idle = (core_idle & 3u) == 3u;
        uint8_t peak = MAX(sched_cpu_load(0), sched_cpu_load(1));
        if (!all_idle && peak >= 65u) {
            low_load_streak = 0;
            desired = max_mhz;
        } else if (all_idle || peak <= 25u) {
            if (low_load_streak < 3u) low_load_streak++;
            if (low_load_streak >= 3u)
                desired = MAX(min_mhz, step_down_mhz(cur_mhz));
        } else {
            low_load_streak = 0;
        }
    }
    uint32_t eff_budget = budget_mw;
    struct proc *curp = proc_current();
    if (curp) {
        uint32_t rg_mw = rgroup_power_budget_mw(curp->rgroup_id);
        if (rg_mw > 0 && (!eff_budget || rg_mw < eff_budget)) eff_budget = rg_mw;
    }
    if (eff_budget > 0 && power_estimate_mw() > eff_budget && desired > min_mhz)
        desired = MAX(min_mhz, step_down_mhz(desired));
    if (thermal_throttled() && desired > 80) desired = 80;
    return desired;
}

static bool g_boot_restored_from_deep = false;
static uint32_t g_max_sleep_lat_us = 0; /* 0 = unconstrained */
static bool g_auto_park_en = (CONFIG_AUTO_CORE_PARK != 0);
static bool g_auto_parked = false;
static uint8_t g_idle_park_streak = 0;
static volatile uint32_t pm_in_transition = 0;

bool power_boot_restored(void) { return g_boot_restored_from_deep; }
void power_set_max_sleep_latency_us(uint32_t us) { g_max_sleep_lat_us = us; }
void power_set_auto_park(bool enable) { g_auto_park_en = enable; if (!enable && g_auto_parked) { smp_unpark_ap(); g_auto_parked = false; } }
void power_auto_unpark_if_needed(void)
{
    if (cpu_id() != 0) return;
    if (g_auto_parked && __sync_bool_compare_and_swap(&g_auto_parked, true, false)) {
        smp_unpark_ap();
        g_idle_park_streak = 0;
    }
}

static int apply_desired(uint32_t desired)
{
    if (desired == cur_mhz) return 0;
    int r = set_frequency(desired);
    if (r == -EBUSY) {
        arch_cpu_relax();
        r = set_frequency(desired);
    }
    if (r < 0) {
        uint32_t irq = spin_lock_irqsave(&power_lock);
        dvfs_dirty = true;
        spin_unlock_irqrestore(&power_lock, irq);
    }
    return r;
}

void power_init(void)
{
    uint32_t sysclk = REG_READ(SYSTEM_SYSCLK_CONF_REG);
    uint32_t per = REG_READ(SYSTEM_CPU_PER_CONF_REG);
    if (REG_READ(RTC_CNTL_STORE0_REG) == 0x44594438u) {
        g_boot_restored_from_deep = true;
        rtc_retain_mask = REG_READ(RTC_CNTL_STORE1_REG);
        uint32_t wake_cnt = REG_READ(RTC_CNTL_STORE3_REG);
        REG_WRITE(RTC_CNTL_STORE0_REG, 0u);
        klog_info("power", "restored from deep sleep (wake_cnt=%u retain=0x%x)",
                  (unsigned)wake_cnt, (unsigned)rtc_retain_mask);
    }
    cur_mhz = read_hw_cpu_mhz();
    last_res_ts = ktime_get_us();
    ets_update_cpu_frequency(cur_mhz);
    time_reprogram_tick();
    rtc_init_stored_dbias();
    klog_info("power", "boot clock %u MHz (sysclk=0x%x per=0x%x)",
            (unsigned)cur_mhz, (unsigned)sysclk, (unsigned)per);
    if (!(g_boot_info.flags & BOOTF_SAFE_MODE) && ((sysclk >> 10) & 3u) == 1u && cur_mhz < 160u) {
        int r = set_frequency(160);
        if (r < 0) klog_warn("power", "initial 160 MHz switch skipped (%d)", r);
    }
    pm_runtime_init();
}

int power_set_cpu_mhz(uint32_t mhz) { return set_frequency(mhz); }
uint32_t power_get_cpu_mhz(void) { return cur_mhz; }

uint32_t power_get_apb_hz(void)
{
    uint32_t sysclk = REG_READ(SYSTEM_SYSCLK_CONF_REG);
    uint32_t src = (sysclk >> 10) & 3u;
    if (src == 0u) {
        uint32_t div = (sysclk & 0x3ffu) + 1u;
        return (CONFIG_XTAL_FREQ_MHZ * 1000000u) / div;
    }
    if (src == 1u) return CONFIG_APB_FREQ_HZ;
    return 17500000u;
}

int power_set_governor(int gov)
{
    if (gov < PM_GOV_PERFORMANCE || gov > PM_GOV_USERSPACE) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&power_lock);
    governor = gov;
    low_load_streak = 0;
    uint32_t desired = compute_desired_locked();
    spin_unlock_irqrestore(&power_lock, irq);
    int r = apply_desired(desired);
    return r < 0 ? r : 0;
}

int power_get_governor(void) { return governor; }

void power_set_qos_mhz(uint32_t lo, uint32_t hi)
{
    uint32_t irq = spin_lock_irqsave(&power_lock);
    if (lo >= 40u && lo <= 240u) min_mhz = supported_ceil(lo);
    if (hi >= min_mhz && hi <= 240u) max_mhz = supported_floor(hi);
    uint32_t desired = compute_desired_locked();
    spin_unlock_irqrestore(&power_lock, irq);
    (void)apply_desired(desired);
}

void power_boost_ms(uint32_t duration_ms)
{
    uint32_t irq = spin_lock_irqsave(&power_lock);
    boost_until_ms = (uint32_t)ktime_get_ms() + duration_ms;
    dvfs_dirty = true;
    spin_unlock_irqrestore(&power_lock, irq);
}

void power_set_budget_mw(uint32_t mw)
{
    uint32_t irq = spin_lock_irqsave(&power_lock);
    budget_mw = mw;
    dvfs_dirty = true;
    spin_unlock_irqrestore(&power_lock, irq);
}

void power_set_retention(uint32_t rtc_mem_mask, bool retain_fast, bool retain_slow)
{
    uint32_t irq = spin_lock_irqsave(&power_lock);
    rtc_retain_mask = rtc_mem_mask;
    rtc_retain_fast = retain_fast;
    rtc_retain_slow = retain_slow;
    spin_unlock_irqrestore(&power_lock, irq);
}

void power_get_stats(struct power_stats *out)
{
    if (!out) return;
    uint32_t irq = spin_lock_irqsave(&power_lock);
    account_residency_locked();
    memcpy(out->freq_residency_us, freq_residency_us, sizeof(freq_residency_us));
    memcpy(out->idle_residency_us, idle_residency_us, sizeof(idle_residency_us));
    out->sleep_entries = sleep_entries;
    out->est_power_mw = power_estimate_mw();
    out->power_budget_mw = budget_mw;
    out->boost_until_ms = boost_until_ms;
    spin_unlock_irqrestore(&power_lock, irq);
}

void power_core_activity(unsigned core, bool idle)
{
    if (core >= CONFIG_MAX_CORES) return;
    uint32_t irq = spin_lock_irqsave(&power_lock);
    account_residency_locked();
    if (idle) core_idle |= BIT(core);
    else core_idle &= ~BIT(core);
    last_cstate[core] = idle ? CSTATE_C1 : CSTATE_C0;
    dvfs_dirty = true;
    spin_unlock_irqrestore(&power_lock, irq);
}

void power_ap_park_service(void)
{
    if (!g_auto_park_en || cpu_id() != 0) return;
    uint32_t l0 = sched_cpu_load(0);
    uint32_t l1 = sched_cpu_load(1);
    if (!g_auto_parked) {
        if (l0 + l1 <= 20u && smp_online_count() > 1u &&
            gdma_active_count() == 0u && work_pending_core(1) == 0u &&
            work_running_count() == 0u && sched_core_can_park(1)) {
            if (++g_idle_park_streak >= 8u) {
                if (smp_park_ap() == 0) {
                    g_auto_parked = true;
                    if (work_pending_core(1) || !sched_core_can_park(1))
                        power_auto_unpark_if_needed();
                }
                g_idle_park_streak = 0;
            }
        } else {
            g_idle_park_streak = 0;
        }
    } else {
        if (l0 >= 45u || work_pending_core(1) > 0u || !sched_core_can_park(1)) {
            smp_unpark_ap();
            g_auto_parked = false;
            g_idle_park_streak = 0;
        }
    }
}

void power_poll_dvfs(void)
{
    uint32_t irq = spin_lock_irqsave(&power_lock);
    if (!dvfs_dirty && !(boost_until_ms && ktime_get_ms() >= boost_until_ms)) {
        spin_unlock_irqrestore(&power_lock, irq);
        power_ap_park_service();
        return;
    }
    if (boost_until_ms && ktime_get_ms() >= boost_until_ms) boost_until_ms = 0;
    dvfs_dirty = false;
    uint32_t desired = compute_desired_locked();
    spin_unlock_irqrestore(&power_lock, irq);
    (void)apply_desired(desired);
    power_ap_park_service();
}

int power_ctl(int op, uint32_t arg)
{
    if (op == DYAD_PWR_SET_GOVERNOR) return power_set_governor((int)arg);
    if (op == DYAD_PWR_BOOST_MS) { power_boost_ms(arg); return 0; }
    if (op == DYAD_PWR_SET_BUDGET_MW) { power_set_budget_mw(arg); return 0; }
    uint32_t irq = spin_lock_irqsave(&power_lock);
    int result = 0;
    switch (op) {
    case DYAD_PWR_SET_MAX_MHZ:
        if (arg < min_mhz || arg > 240) result = -EINVAL;
        else max_mhz = supported_floor(arg);
        break;
    case DYAD_PWR_SET_MIN_MHZ:
        if (arg < 40 || arg > max_mhz) result = -EINVAL;
        else min_mhz = supported_ceil(arg);
        break;
    case DYAD_PWR_ALLOW_CSTATE:
        if (arg > CSTATE_C8) result = -EINVAL;
        else max_cstate = (uint8_t)arg;
        break;
    default:
        result = -EINVAL;
    }
    uint32_t desired = result ? cur_mhz : compute_desired_locked();
    spin_unlock_irqrestore(&power_lock, irq);
    if (!result) {
        int r = apply_desired(desired);
        if (r < 0) result = r;
    }
    return result;
}

static uint64_t rtc_slow_ticks(void)
{
    REG_WRITE(RTC_CNTL_TIME_UPDATE_REG, BIT(31));
    memw();
    udelay(40);
    return ((uint64_t)(REG_READ(RTC_CNTL_TIME1_REG) & 0xffffu) << 32) |
            REG_READ(RTC_CNTL_TIME0_REG);
}

static void program_rtc_wakeup_timer(uint32_t wakeup_us)
{
    if (!wakeup_us) return;
    uint32_t slow_hz = time_rtc_slow_hz();
    uint64_t now = rtc_slow_ticks();
    uint64_t ticks = now + ((uint64_t)wakeup_us * (uint64_t)slow_hz) / 1000000ull;
    REG_WRITE(RTC_CNTL_SLP_TIMER0_REG, (uint32_t)(ticks & 0xffffffffu));
    REG_WRITE(RTC_CNTL_SLP_TIMER1_REG, (uint32_t)((ticks >> 32) & 0xffffu) | BIT(16));
    REG_SET_BIT(RTC_CNTL_WAKEUP_STATE_REG, BIT(3) << 15);
    memw();
}

int power_set_wakeup_gpio(int pin, int level)
{
    /* ESP32-S3 RTC GPIOs for EXT0 wakeup are GPIO 0..21 */
    if (pin < -1 || pin > 21) return -EINVAL;
    if (pin < 0) {
        REG_CLR_BIT(RTC_CNTL_WAKEUP_STATE_REG, BIT(0) << 15);
        memw();
        return 0;
    }
    /* RTC_IO_EXT_WAKEUP0_REG = 0x600084c0u, level bit in RTC_CNTL_EXT_WAKEUP_CONF bit 30 */
    REG_WRITE(0x600084c0u, (uint32_t)pin << 27);
    if (level) REG_SET_BIT(RTC_CNTL_EXT_WAKEUP_CONF, BIT(30));
    else       REG_CLR_BIT(RTC_CNTL_EXT_WAKEUP_CONF, BIT(30));
    REG_SET_BIT(RTC_CNTL_WAKEUP_STATE_REG, BIT(0) << 15);
    memw();
    return 0;
}

extern uint32_t blk_queue_depth(void);
extern int blk_run_queue(void);

static uint32_t deep_sleep_wakeups = 0;

uint32_t power_estimate_energy_uj(uint32_t mhz, uint32_t dur_us)
{
    uint32_t mw = (mhz >= 240u) ? 280u : (mhz >= 160u) ? 190u : (mhz >= 80u) ? 115u : 65u;
    return (uint32_t)(((uint64_t)mw * (uint64_t)dur_us) / 1000ull);
}

uint32_t sched_energy_cost(int core, uint32_t est_us)
{
    uint32_t mw = power_estimate_mw();
    uint32_t load = sched_cpu_load(core);
    return (uint32_t)(((uint64_t)mw * (100u + load) * est_us) / 100000ull);
}

int power_enter_sleep(uint8_t cstate, uint32_t wakeup_us)
{
    if (cpu_id() != 0) return -EPERM;
    if (cstate >= CSTATE_C6) {
        if (gdma_active_count() > 0u || work_running_count() > 0u || blk_queue_depth() > 0u)
            return -EBUSY;
    }
    bool parked = false;
    if (cstate >= CSTATE_C3 && smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    if (cstate == CSTATE_C3 || cstate == CSTATE_C6) {
        ktime_t t0 = ktime_get_us();
        uint64_t rtc_before = cstate == CSTATE_C6 ? rtc_slow_ticks() : 0;
        uint32_t saved_dig = REG_READ(RTC_CNTL_DIG_PWC_REG);
        uint32_t saved_timer0 = REG_READ(RTC_CNTL_SLP_TIMER0_REG);
        uint32_t saved_timer1 = REG_READ(RTC_CNTL_SLP_TIMER1_REG);
        uint32_t saved_wake = REG_READ(RTC_CNTL_WAKEUP_STATE_REG) & (BIT(3) << 15);
        if (wakeup_us) program_rtc_wakeup_timer(wakeup_us);
        uint32_t saved_clk = REG_READ(SYSCON_WIFI_CLK_EN_REG);
        uint32_t saved_pwc = REG_READ(RTC_CNTL_PWC_REG);
        REG_CLR_BIT(SYSCON_WIFI_CLK_EN_REG, 0x007b0f8fu);
        if (cstate == CSTATE_C6) {
            /* Light sleep: keep digital domain & RAM retained (DG_WRAP_PD_EN=0) */
            REG_CLR_BIT(RTC_CNTL_DIG_PWC_REG, BIT(31));
            REG_SET_BIT(RTC_CNTL_STATE0_REG, BIT(31)); /* SLEEP_EN */
            sleep_entries++;
            __asm__ volatile("waiti 0");
            REG_CLR_BIT(RTC_CNTL_STATE0_REG, BIT(31));
        } else {
            __asm__ volatile("waiti 0");
        }
        REG_WRITE(RTC_CNTL_PWC_REG, saved_pwc);
        REG_WRITE(RTC_CNTL_DIG_PWC_REG, saved_dig);
        REG_WRITE(SYSCON_WIFI_CLK_EN_REG, saved_clk);
        if (wakeup_us) {
            REG_WRITE(RTC_CNTL_SLP_TIMER0_REG, saved_timer0);
            REG_WRITE(RTC_CNTL_SLP_TIMER1_REG, saved_timer1);
            REG_CLR_BIT(RTC_CNTL_WAKEUP_STATE_REG, BIT(3) << 15);
            REG_SET_BIT(RTC_CNTL_WAKEUP_STATE_REG, saved_wake);
        }
        memw();
        ktime_t dt = ktime_get_us() - t0;
        uint64_t elapsed = dt > 0 ? (uint64_t)dt : 0;
        if (cstate == CSTATE_C6) {
            uint64_t ticks = (rtc_slow_ticks() - rtc_before) & ((1ull << 48) - 1u);
            uint32_t hz = time_rtc_slow_hz();
            elapsed = (ticks / hz) * 1000000u + ((ticks % hz) * 1000000u) / hz;
            if (dt > 0 && elapsed > (uint64_t)dt)
                time_account_suspend_us(elapsed - (uint64_t)dt);
        }
        idle_residency_us[cstate] += elapsed;
        if (parked) smp_unpark_ap();
        last_cstate[0] = cstate;
        return 0;
    }
    if (cstate == CSTATE_C8) {
        /* Deep sleep: configure retention domains, RTC timer wakeup, enter SLEEP_EN */
        uint32_t pwc = REG_READ(RTC_CNTL_PWC_REG);
        if (rtc_retain_fast) pwc &= ~BIT(3); else pwc |= BIT(3);
        if (rtc_retain_slow) pwc &= ~BIT(2); else pwc |= BIT(2);
        REG_WRITE(RTC_CNTL_PWC_REG, pwc);
        REG_WRITE(RTC_CNTL_STORE0_REG, 0x44594438u); /* "DYD8" deep-sleep marker */
        REG_WRITE(RTC_CNTL_STORE1_REG, rtc_retain_mask);
        REG_WRITE(RTC_CNTL_STORE2_REG, (uint32_t)(ktime_get_us() & 0xffffffffu));
        REG_WRITE(RTC_CNTL_STORE3_REG, ++deep_sleep_wakeups);
        if (wakeup_us) program_rtc_wakeup_timer(wakeup_us);
        REG_SET_BIT(RTC_CNTL_DIG_PWC_REG, BIT(31)); /* DG_WRAP_PD_EN */
        REG_SET_BIT(RTC_CNTL_DIG_ISO_REG, BIT(31)); /* DG_WRAP_ISO */
        sleep_entries++;
        memw();
        REG_SET_BIT(RTC_CNTL_STATE0_REG, BIT(31)); /* SLEEP_EN */
        __asm__ volatile("waiti 0");
        /* If running under emulation where waiti returns, restore safely */
        REG_CLR_BIT(RTC_CNTL_STATE0_REG, BIT(31));
        REG_CLR_BIT(RTC_CNTL_DIG_ISO_REG, BIT(31));
        REG_CLR_BIT(RTC_CNTL_DIG_PWC_REG, BIT(31));
        if (parked) smp_unpark_ap();
        last_cstate[0] = CSTATE_C8;
        return 0;
    }
    if (max_cstate >= CSTATE_C1) __asm__ volatile("waiti 0");
    return 0;
}

uint8_t power_select_cstate(ktime_t next_event_us)
{
    if (next_event_us < 500 || max_cstate == CSTATE_C0) return CSTATE_C0;
    uint32_t lat_cap = g_max_sleep_lat_us;
    if (max_cstate >= CSTATE_C8 && next_event_us >= 100000 &&
        gdma_active_count() == 0u && work_running_count() == 0u &&
        blk_queue_depth() == 0u && (!lat_cap || lat_cap >= 15000u))
        return CSTATE_C8;
    if (max_cstate >= CSTATE_C6 && next_event_us >= 10000 &&
        gdma_active_count() == 0u && work_running_count() == 0u &&
        blk_queue_depth() == 0u && (!lat_cap || lat_cap >= 2000u))
        return CSTATE_C6;
    if (max_cstate >= CSTATE_C3 && next_event_us >= 2000 &&
        (!lat_cap || lat_cap >= 500u))
        return CSTATE_C3;
    return (max_cstate >= CSTATE_C1) ? CSTATE_C1 : CSTATE_C0;
}

int power_suspend_system(uint8_t cstate, uint32_t wakeup_us)
{
    if (cpu_id() != 0) return -EPERM;
    if (!__sync_bool_compare_and_swap(&pm_in_transition, 0u, 1u)) return -EBUSY;
    if (cstate >= CSTATE_C6) {
        if (blk_queue_depth() > 0u) (void)blk_run_queue();
        if (gdma_active_count() > 0u || work_running_count() > 0u || blk_queue_depth() > 0u) {
            pm_in_transition = 0u;
            return -EBUSY;
        }
    }
    int fr = proc_freeze_all_wait(50000u);
    if (fr < 0) {
        pm_in_transition = 0u;
        return fr;
    }
    int sr = dm_suspend_all();
    if (sr < 0) {
        proc_freeze_all(false);
        pm_in_transition = 0u;
        return sr;
    }
    extern volatile uint32_t g_fi_active_mask;
    extern bool fi_should_fail(int kind);
    extern uint32_t rb_timer_coalesce_us(uint32_t deadline_us, uint32_t window_us);
    if ((g_fi_active_mask & BIT(4)) && fi_should_fail(4)) {
        (void)dm_resume_all();
        proc_freeze_all(false);
        pm_in_transition = 0u;
        return -EBUSY;
    }
    if (wakeup_us >= 10000u)
        wakeup_us = rb_timer_coalesce_us(wakeup_us, 1000u);
    int r = power_enter_sleep(cstate, wakeup_us);
    int rr = dm_resume_all();
    if (rr < 0) klog_err("power", "device resume returned %d", rr);
    proc_freeze_all(false);
    pm_in_transition = 0u;
    return (r < 0) ? r : rr;
}

void power_idle_enter(int core, ktime_t next_event_us)
{
    extern bool pwr_sleep_worth_it(uint32_t idle_us, uint32_t entry_lat_us,
                                   uint32_t active_mw, uint32_t sleep_mw, uint32_t entry_uj);
    if (core == 0 && CONFIG_TICKLESS) {
        uint8_t target = power_select_cstate(next_event_us);
        uint32_t idle_u = (next_event_us > 0) ? (uint32_t)MIN(next_event_us, (ktime_t)500000) : 0u;
        if (target >= CSTATE_C6 && pwr_sleep_worth_it(idle_u, 4000u, 120u, 5u, 600u)) {
            (void)power_suspend_system(target, idle_u);
            return;
        }
        if (target == CSTATE_C3 && pwr_sleep_worth_it(idle_u, 1500u, 120u, 25u, 250u)) {
            (void)power_enter_sleep(CSTATE_C3, (uint32_t)MIN(next_event_us, (ktime_t)50000));
            return;
        }
    }
    if (max_cstate >= CSTATE_C1) __asm__ volatile("waiti 0");
    else arch_cpu_relax();
    (void)core;
}

uint8_t power_last_cstate(void) { return last_cstate[cpu_id()]; }

void power_snapshot(struct dyad_pm_state *state)
{
    memset(state, 0, sizeof(*state));
    uint32_t irq = spin_lock_irqsave(&power_lock);
    state->version = 2;
    state->cpu_mhz = cur_mhz;
    state->min_mhz = min_mhz;
    state->max_mhz = max_mhz;
    state->governor = governor;
    state->idle_mask = core_idle;
    state->cstate = max_cstate;
    spin_unlock_irqrestore(&power_lock, irq);
    pm_runtime_snapshot(state);
}

XIP_TEXT int power_format(char *buf, size_t n)
{
    struct power_stats st;
    power_get_stats(&st);
    static const char *const gnames[] = {
        "performance", "ondemand", "powersave", "conservative", "loadutil", "userspace"
    };
    const char *gn = (governor >= 0 && governor <= 5) ? gnames[governor] : "unknown";
    return snprintf(buf, n,
        "cpu_mhz=%u min=%u max=%u gov=%s max_cstate=%u est_mw=%u budget_mw=%u sleeps=%u\n"
        "auto_park=%u parked=%u deep_restored=%u max_lat_us=%u\n"
        "freq_us: 40M=%u 80M=%u 160M=%u 240M=%u\n"
        "idle_us: C0=%u C1=%u C3=%u C6=%u C8=%u\n",
        (unsigned)cur_mhz, (unsigned)min_mhz, (unsigned)max_mhz, gn,
        (unsigned)max_cstate, (unsigned)st.est_power_mw, (unsigned)st.power_budget_mw,
        (unsigned)st.sleep_entries,
        g_auto_park_en ? 1u : 0u, g_auto_parked ? 1u : 0u,
        g_boot_restored_from_deep ? 1u : 0u, (unsigned)g_max_sleep_lat_us,
        (unsigned)st.freq_residency_us[0], (unsigned)st.freq_residency_us[1],
        (unsigned)st.freq_residency_us[2], (unsigned)st.freq_residency_us[3],
        (unsigned)st.idle_residency_us[0], (unsigned)st.idle_residency_us[1],
        (unsigned)st.idle_residency_us[2], (unsigned)st.idle_residency_us[3],
        (unsigned)st.idle_residency_us[4]);
}
