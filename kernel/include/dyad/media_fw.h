/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_MEDIA_FW_H
#define DYAD_MEDIA_FW_H

#include <dyad/kernel.h>

/* Audio Engine: locked session registry with generation handles, multi-stream mixer, drift */
int  audio_session_open(uint32_t sample_rate, uint8_t channels, uint8_t vol_pct);
int  audio_session_open_pid(int pid, uint32_t sample_rate, uint8_t channels, uint8_t vol_pct);
int  audio_session_set_vol(int sid, uint8_t vol_pct);
void audio_session_close(int sid);
int  audio_mix_streams(int16_t *out, const int16_t *const *in, const uint8_t *vols,
                       int nstreams, uint32_t samples);
uint32_t audio_drift_adjust_div(uint32_t base_div, int32_t ppm_err);

/* Display Compositor: locked surfaces, bounds-checked dirty-rect, FB lifetime ref, VSYNC swap */
struct disp_rect { uint16_t x, y, w, h; };
int  disp_surface_create(uint16_t w, uint16_t h, uint16_t *fb_ptr);
int  disp_surface_create_pid(int pid, uint16_t w, uint16_t h, uint16_t *fb_ptr);
void disp_surface_destroy(int sid);
int  disp_surface_dirty(int sid, const struct disp_rect *r);
int  disp_surface_get_dirty(int sid, struct disp_rect *out);
void disp_surface_clear_dirty(int sid);
int  disp_swap_vsync(int sid, uint16_t *next_fb);
uint16_t disp_blend_rgb565(uint16_t dst, uint16_t src, uint8_t alpha);

/* Camera frame queue with timestamps, dropped counter & explicit frame ownership */
int  cam_fq_push(uint32_t buf_idx, uint64_t ts_us, uint32_t bytes);
int  cam_fq_pop(uint32_t *buf_idx, uint64_t *ts_us, uint32_t *bytes);
void cam_fq_release(uint32_t buf_idx);
uint32_t cam_fq_dropped_count(void);

/* Generic Sensor registry (ADC/I2C/ULP calibration metadata) */
int  sensor_reg(const char *name, uint8_t bus, uint8_t addr, int32_t scale_q8, int32_t offset);
int  sensor_apply_cal(int id, int32_t raw);

/* Unified Input Framework (GPIO/Touch/USB-HID event ring with overflow counter) */
struct dyad_input_ev {
    uint8_t  src;   /* 0=gpio, 1=touch, 2=usb_kbd, 3=usb_mouse */
    uint8_t  type;
    uint16_t code;
    int32_t  value;
};
int  input_push(const struct dyad_input_ev *ev);
int  input_pop(struct dyad_input_ev *out);
uint32_t input_overflow_count(void);

void media_release_pid(int pid);

#endif
