/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

static int probe(uint32_t flags)
{
    int handle = dyad_region_create(4096, flags);
    if (handle < 0) return 10;
    struct dyad_region_info info;
    if (dyad_region_info(handle, &info) < 0 || info.size != 4096 || info.placement != DYAD_REGION_LOCAL)
        return 11;
    const uint32_t marker = 0x64796164u;
    uint32_t result = 0;
    if (dyad_region_write(handle, 4092, &marker, sizeof(marker)) != sizeof(marker)) return 12;
    if (dyad_region_read(handle, 4092, &result, sizeof(result)) != sizeof(result) || result != marker)
        return 13;
    if (dyad_region_read(handle, 4093, &result, sizeof(result)) != -DYAD_EINVAL) return 14;
    if (dyad_region_destroy(handle) < 0) return 15;
    if (dyad_region_read(handle, 0, &result, sizeof(result)) != -DYAD_EBADF) return 16;
    return 0;
}

int main(void)
{
    int rc = probe(DYAD_REGION_INTERNAL);
    if (rc) return rc;
    struct dyad_meminfo info;
    if (dyad_meminfo(&info) < 0) return 17;
    return info.psram_total ? probe(DYAD_REGION_PSRAM) : 0;
}
