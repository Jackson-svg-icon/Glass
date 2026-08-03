/* SPDX-License-Identifier: MIT */
#include "agxkmd_dispatch.h"

int agxkmd_ioctl_id_from_ctl(uint32_t ctl, uint32_t *out_id)
{
    if (out_id == NULL)
        return -1;

    for (uint32_t id = 0; id < AGXKMD_IOCTL_ID_COUNT; id++) {
        if (NTASI_KMD_UAPI_CTL(id) == ctl) {
            *out_id = id;
            return 0;
        }
    }
    return -1;
}
