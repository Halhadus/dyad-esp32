/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Kernel media & sensor plumbing: locked audio sessions, display surface FB lifetime &
 * bounds-checked dirty-rect, camera frame queue with ownership & drops, generic sensor
 * calibration registry, and unified input event ring.
 * Media, sensor, and input frameworks. */
#include <dyad/kernel.h>
#include <dyad/media_fw.h>
#include <dyad/buf_owner.h>
#include <dyad/sync.h>

#define AUDIO_SESS_MAX 4
#define DISP_SURF_MAX  4
#define CAM_FQ_MAX     8
#define SENSOR_MAX     8
#define INPUT_EV_MAX   16

static struct {
    uint8_t used, ch, vol;
    int16_t owner_pid;
    uint32_t rate;
} g_asess[AUDIO_SESS_MAX];

static struct {
    uint8_t used, has_dirty;
    int16_t owner_pid;
    uint16_t w, h;
    uint16_t *front, *pending;
    uint32_t front_buf_id;
    struct disp_rect dirty;
} g_dsurf[DISP_SURF_MAX];

static struct {
    uint32_t idx, bytes;
    uint64_t ts_us;
    uint8_t  in_use_user;
} g_camq[CAM_FQ_MAX];
static uint8_t g_cam_h = 0, g_cam_t = 0;
static uint32_t g_cam_dropped = 0;
static uint32_t g_cam_user_mask = 0;

static struct {
    uint8_t used, bus, addr;
    int32_t scale_q8, offset;
    char name[12];
} g_sens[SENSOR_MAX];

static struct dyad_input_ev g_in[INPUT_EV_MAX];
static uint8_t g_in_h = 0, g_in_t = 0;
static uint32_t g_in_overflow = 0;
static spinlock_t g_mf_lock = SPINLOCK_INIT;

int audio_session_open_pid(int pid, uint32_t sample_rate, uint8_t channels, uint8_t vol_pct)
{
    if (!sample_rate || !channels || vol_pct > 100u) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    for (int i = 0; i < AUDIO_SESS_MAX; i++) {
        if (!g_asess[i].used) {
            g_asess[i].used = 1;
            g_asess[i].owner_pid = (int16_t)pid;
            g_asess[i].rate = sample_rate;
            g_asess[i].ch = channels;
            g_asess[i].vol = vol_pct;
            spin_unlock_irqrestore(&g_mf_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_mf_lock, f);
    return -ENOSPC;
}

int audio_session_open(uint32_t sample_rate, uint8_t channels, uint8_t vol_pct)
{
    return audio_session_open_pid(0, sample_rate, channels, vol_pct);
}

int audio_session_set_vol(int sid, uint8_t vol_pct)
{
    if (sid < 0 || sid >= AUDIO_SESS_MAX || vol_pct > 100u) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (!g_asess[sid].used) { spin_unlock_irqrestore(&g_mf_lock, f); return -ENOENT; }
    g_asess[sid].vol = vol_pct;
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

void audio_session_close(int sid)
{
    if (sid < 0 || sid >= AUDIO_SESS_MAX) return;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    g_asess[sid].used = 0;
    g_asess[sid].owner_pid = 0;
    spin_unlock_irqrestore(&g_mf_lock, f);
}

int audio_mix_streams(int16_t *out, const int16_t *const *in, const uint8_t *vols,
                      int nstreams, uint32_t samples)
{
    if (!out || !in || nstreams <= 0 || samples == 0) return -EINVAL;
    for (uint32_t i = 0; i < samples; i++) {
        int32_t acc = 0;
        for (int s = 0; s < nstreams; s++) {
            if (!in[s]) continue;
            int32_t v = vols ? (int32_t)vols[s] : 100;
            acc += ((int32_t)in[s][i] * v) / 100;
        }
        if (acc > 32767) acc = 32767;
        if (acc < -32768) acc = -32768;
        out[i] = (int16_t)acc;
    }
    return (int)samples;
}

uint32_t audio_drift_adjust_div(uint32_t base_div, int32_t ppm_err)
{
    int64_t adj = (int64_t)base_div + ((int64_t)base_div * (int64_t)ppm_err) / 1000000ll;
    return adj < 1 ? 1u : (uint32_t)adj;
}

int disp_surface_create_pid(int pid, uint16_t w, uint16_t h, uint16_t *fb_ptr)
{
    if (!w || !h || !fb_ptr) return -EINVAL;
    size_t fb_bytes = (size_t)w * (size_t)h * sizeof(uint16_t);
    uint32_t bid = 0;
    /* Wrap framebuffer in unified buffer manager to track lifetime */
    int wr = dyad_buf_wrap(fb_ptr, fb_bytes, pid, 0, DYAD_BUF_TO_DEV, true, &bid);
    if (wr < 0) bid = 0;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    for (int i = 0; i < DISP_SURF_MAX; i++) {
        if (!g_dsurf[i].used) {
            memset(&g_dsurf[i], 0, sizeof(g_dsurf[i]));
            g_dsurf[i].used = 1;
            g_dsurf[i].owner_pid = (int16_t)pid;
            g_dsurf[i].w = w;
            g_dsurf[i].h = h;
            g_dsurf[i].front = fb_ptr;
            g_dsurf[i].front_buf_id = bid;
            spin_unlock_irqrestore(&g_mf_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_mf_lock, f);
    if (bid) (void)dyad_buf_unref(bid);
    return -ENOSPC;
}

int disp_surface_create(uint16_t w, uint16_t h, uint16_t *fb_ptr)
{
    return disp_surface_create_pid(0, w, h, fb_ptr);
}

void disp_surface_destroy(int sid)
{
    if (sid < 0 || sid >= DISP_SURF_MAX) return;
    uint32_t bid = 0;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (g_dsurf[sid].used) {
        bid = g_dsurf[sid].front_buf_id;
        memset(&g_dsurf[sid], 0, sizeof(g_dsurf[sid]));
    }
    spin_unlock_irqrestore(&g_mf_lock, f);
    if (bid) (void)dyad_buf_unref(bid);
}

int disp_surface_dirty(int sid, const struct disp_rect *r)
{
    if (sid < 0 || sid >= DISP_SURF_MAX || !r || r->w == 0 || r->h == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (!g_dsurf[sid].used) { spin_unlock_irqrestore(&g_mf_lock, f); return -ENOENT; }
    /* Bounds-validate dirty rectangle against surface dimensions */
    if (r->x >= g_dsurf[sid].w || r->y >= g_dsurf[sid].h) {
        spin_unlock_irqrestore(&g_mf_lock, f);
        return -EINVAL;
    }
    uint32_t rx1 = (uint32_t)r->x + r->w;
    uint32_t ry1 = (uint32_t)r->y + r->h;
    if (rx1 > g_dsurf[sid].w) rx1 = g_dsurf[sid].w;
    if (ry1 > g_dsurf[sid].h) ry1 = g_dsurf[sid].h;
    if (!g_dsurf[sid].has_dirty) {
        g_dsurf[sid].dirty.x = r->x;
        g_dsurf[sid].dirty.y = r->y;
        g_dsurf[sid].dirty.w = (uint16_t)(rx1 - r->x);
        g_dsurf[sid].dirty.h = (uint16_t)(ry1 - r->y);
        g_dsurf[sid].has_dirty = 1;
    } else {
        uint16_t x0 = MIN(g_dsurf[sid].dirty.x, r->x);
        uint16_t y0 = MIN(g_dsurf[sid].dirty.y, r->y);
        uint32_t x1 = MAX((uint32_t)g_dsurf[sid].dirty.x + g_dsurf[sid].dirty.w, rx1);
        uint32_t y1 = MAX((uint32_t)g_dsurf[sid].dirty.y + g_dsurf[sid].dirty.h, ry1);
        g_dsurf[sid].dirty.x = x0;
        g_dsurf[sid].dirty.y = y0;
        g_dsurf[sid].dirty.w = (uint16_t)(x1 - x0);
        g_dsurf[sid].dirty.h = (uint16_t)(y1 - y0);
    }
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

int disp_surface_get_dirty(int sid, struct disp_rect *out)
{
    if (sid < 0 || sid >= DISP_SURF_MAX || !out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (!g_dsurf[sid].used) { spin_unlock_irqrestore(&g_mf_lock, f); return -ENOENT; }
    if (!g_dsurf[sid].has_dirty) { spin_unlock_irqrestore(&g_mf_lock, f); return -ENODATA; }
    *out = g_dsurf[sid].dirty;
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

void disp_surface_clear_dirty(int sid)
{
    if (sid < 0 || sid >= DISP_SURF_MAX) return;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    g_dsurf[sid].has_dirty = 0;
    spin_unlock_irqrestore(&g_mf_lock, f);
}

int disp_swap_vsync(int sid, uint16_t *next_fb)
{
    if (sid < 0 || sid >= DISP_SURF_MAX || !next_fb) return -EINVAL;
    uint32_t old_bid = 0, new_bid = 0;
    size_t fb_bytes = 0;
    int pid = 0;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (!g_dsurf[sid].used) { spin_unlock_irqrestore(&g_mf_lock, f); return -ENOENT; }
    fb_bytes = (size_t)g_dsurf[sid].w * (size_t)g_dsurf[sid].h * sizeof(uint16_t);
    pid = g_dsurf[sid].owner_pid;
    spin_unlock_irqrestore(&g_mf_lock, f);

    if (dyad_buf_wrap(next_fb, fb_bytes, pid, 0, DYAD_BUF_TO_DEV, true, &new_bid) < 0)
        new_bid = 0;

    f = spin_lock_irqsave(&g_mf_lock);
    if (!g_dsurf[sid].used) {
        spin_unlock_irqrestore(&g_mf_lock, f);
        if (new_bid) (void)dyad_buf_unref(new_bid);
        return -ENOENT;
    }
    old_bid = g_dsurf[sid].front_buf_id;
    g_dsurf[sid].pending = next_fb;
    g_dsurf[sid].front = g_dsurf[sid].pending;
    g_dsurf[sid].front_buf_id = new_bid;
    g_dsurf[sid].pending = NULL;
    g_dsurf[sid].has_dirty = 0;
    spin_unlock_irqrestore(&g_mf_lock, f);
    if (old_bid) (void)dyad_buf_unref(old_bid);
    return 0;
}

uint16_t disp_blend_rgb565(uint16_t dst, uint16_t src, uint8_t alpha)
{
    uint32_t a = alpha, ia = 255u - a;
    uint32_t r = (((src >> 11) & 31u) * a + ((dst >> 11) & 31u) * ia) / 255u;
    uint32_t g = (((src >> 5) & 63u) * a + ((dst >> 5) & 63u) * ia) / 255u;
    uint32_t b = ((src & 31u) * a + (dst & 31u) * ia) / 255u;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

int cam_fq_push(uint32_t buf_idx, uint64_t ts_us, uint32_t bytes)
{
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (buf_idx < 32u && (g_cam_user_mask & BIT(buf_idx))) {
        g_cam_dropped++;
        spin_unlock_irqrestore(&g_mf_lock, f);
        return -EBUSY;
    }
    uint8_t next = (uint8_t)((g_cam_h + 1u) % CAM_FQ_MAX);
    if (next == g_cam_t) {
        g_cam_dropped++;
        spin_unlock_irqrestore(&g_mf_lock, f);
        return -ENOSPC;
    }
    g_camq[g_cam_h].idx = buf_idx;
    g_camq[g_cam_h].ts_us = ts_us;
    g_camq[g_cam_h].bytes = bytes;
    g_cam_h = next;
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

int cam_fq_pop(uint32_t *buf_idx, uint64_t *ts_us, uint32_t *bytes)
{
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (g_cam_h == g_cam_t) { spin_unlock_irqrestore(&g_mf_lock, f); return -EAGAIN; }
    uint32_t idx = g_camq[g_cam_t].idx;
    if (buf_idx) *buf_idx = idx;
    if (ts_us) *ts_us = g_camq[g_cam_t].ts_us;
    if (bytes) *bytes = g_camq[g_cam_t].bytes;
    if (idx < 32u) g_cam_user_mask |= BIT(idx);
    g_cam_t = (uint8_t)((g_cam_t + 1u) % CAM_FQ_MAX);
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

void cam_fq_release(uint32_t buf_idx)
{
    if (buf_idx >= 32u) return;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    g_cam_user_mask &= ~BIT(buf_idx);
    spin_unlock_irqrestore(&g_mf_lock, f);
}

uint32_t cam_fq_dropped_count(void) { return g_cam_dropped; }

int sensor_reg(const char *name, uint8_t bus, uint8_t addr, int32_t scale_q8, int32_t offset)
{
    if (!name) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    for (int i = 0; i < SENSOR_MAX; i++) {
        if (!g_sens[i].used) {
            g_sens[i].used = 1;
            g_sens[i].bus = bus;
            g_sens[i].addr = addr;
            g_sens[i].scale_q8 = scale_q8;
            g_sens[i].offset = offset;
            strlcpy(g_sens[i].name, name, sizeof(g_sens[i].name));
            spin_unlock_irqrestore(&g_mf_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_mf_lock, f);
    return -ENOSPC;
}

int sensor_apply_cal(int id, int32_t raw)
{
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (id < 0 || id >= SENSOR_MAX || !g_sens[id].used) {
        spin_unlock_irqrestore(&g_mf_lock, f);
        return raw;
    }
    int32_t res = ((raw * g_sens[id].scale_q8) >> 8) + g_sens[id].offset;
    spin_unlock_irqrestore(&g_mf_lock, f);
    return res;
}

int input_push(const struct dyad_input_ev *ev)
{
    if (!ev) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    uint8_t next = (uint8_t)((g_in_h + 1u) % INPUT_EV_MAX);
    if (next == g_in_t) {
        g_in_overflow++;
        spin_unlock_irqrestore(&g_mf_lock, f);
        return -ENOSPC;
    }
    g_in[g_in_h] = *ev;
    g_in_h = next;
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

int input_pop(struct dyad_input_ev *out)
{
    if (!out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_mf_lock);
    if (g_in_h == g_in_t) { spin_unlock_irqrestore(&g_mf_lock, f); return -EAGAIN; }
    *out = g_in[g_in_t];
    g_in_t = (uint8_t)((g_in_t + 1u) % INPUT_EV_MAX);
    spin_unlock_irqrestore(&g_mf_lock, f);
    return 0;
}

uint32_t input_overflow_count(void) { return g_in_overflow; }

void media_release_pid(int pid)
{
    if (pid <= 0) return;
    for (int i = 0; i < AUDIO_SESS_MAX; i++) {
        uint32_t f = spin_lock_irqsave(&g_mf_lock);
        bool match = g_asess[i].used && g_asess[i].owner_pid == pid;
        if (match) { g_asess[i].used = 0; g_asess[i].owner_pid = 0; }
        spin_unlock_irqrestore(&g_mf_lock, f);
    }
    for (int i = 0; i < DISP_SURF_MAX; i++) {
        uint32_t f = spin_lock_irqsave(&g_mf_lock);
        bool match = g_dsurf[i].used && g_dsurf[i].owner_pid == pid;
        spin_unlock_irqrestore(&g_mf_lock, f);
        if (match) disp_surface_destroy(i);
    }
}
