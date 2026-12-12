/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../CentauriPcieCore.h"

struct sim_pcie {
    uint32_t port[0x1000];
    uint8_t ecam[3][256];
};

static int sim_read(void *ctx, enum cen_pcie_space space, unsigned fn,
                    uint32_t off, unsigned width, uint32_t *val)
{
    struct sim_pcie *s = ctx;
    if (space == CEN_PORT) {
        if (off >= sizeof(s->port) || (off & 3u) != 0) return -1;
        *val = s->port[off / 4u];
        return 0;
    }
    if (space == CEN_ECAM && fn < 3u && off + width <= 256u) {
        uint32_t v = 0;
        for (unsigned i = 0; i < width; i++)
            v |= (uint32_t)s->ecam[fn][off + i] << (8u * i);
        *val = v;
        return 0;
    }
    return -1;
}

static int sim_write(void *ctx, enum cen_pcie_space space, unsigned fn,
                     uint32_t off, unsigned width, uint32_t val)
{
    struct sim_pcie *s = ctx;
    if (space == CEN_PORT) {
        if (off >= sizeof(s->port) || (off & 3u) != 0) return -1;
        s->port[off / 4u] = val;
        return 0;
    }
    if (space == CEN_ECAM && fn < 3u && off + width <= 256u) {
        for (unsigned i = 0; i < width; i++)
            s->ecam[fn][off + i] = (uint8_t)(val >> (8u * i));
        return 0;
    }
    return -1;
}

static void sim_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

int main(void)
{
    struct sim_pcie sim;
    struct cen_pcie p;

    memset(&sim, 0, sizeof(sim));
    memset(&p, 0, sizeof(p));
    p.io.context = &sim;
    p.io.read = sim_read;
    p.io.write = sim_write;
    p.io.delay_us = sim_delay;
    p.ready = 1;
    p.msi_multi = 1;

    /* Invalid vector count / base must fail cleanly */
    assert(cen_pcie_enable_msi_doorbell(&p, 0, 0) != 0);
    assert(cen_pcie_enable_msi_doorbell(&p, 33, 0) != 0);
    assert(cen_pcie_enable_msi_doorbell(&p, 16, 250) != 0);
    assert(p.msi_doorbell_enabled == 0);

    /* Enable 10 MSI vectors at base 0 (covers Alpha data-tx 3 and data-rx 8) */
    assert(cen_pcie_enable_msi_doorbell(&p, 10, 0) == 0);
    assert(p.msi_doorbell_enabled == 1);
    assert(p.msi_doorbell_vectors == 10u);
    assert(sim.port[CEN_PCIE_PORT_MSIADDR / 4u] == 0xfffff000u);
    assert(sim.port[CEN_PCIE_PORT_MSIADDR_HI / 4u] == 0u);
    assert(sim.port[CEN_PCIE_PORT_MSIBASE / 4u] == 0u);
    assert(sim.port[CEN_PCIE_PORT_MSICFG / 4u] == 0x51u);
    for (uint32_t i = 0; i < 10u; i++) {
        assert(sim.port[(CEN_PCIE_PORT_MSIMAP / 4u) + i] ==
               (CEN_PCIE_PORT_MSIMAP_ENABLE | i));
    }

    puts("centauri-pcie-msi: doorbell + MSIMAP + readback tests passed");
    return 0;
}
