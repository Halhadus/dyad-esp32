/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

static uint8_t ckpt_buf[512];

int main(void)
{
    int saved = dyad_checkpoint_move(ckpt_buf, sizeof(ckpt_buf));
    if (saved < 0) return saved;
    if (saved == 0) return -DYAD_EPROTO;

    int restored = dyad_checkpoint_read(ckpt_buf, (size_t)saved);
    if (restored < 0) return restored;

    dyad_klog(DYAD_LOG_INFO, "local checkpoint save/restore OK");
    return 0;
}
