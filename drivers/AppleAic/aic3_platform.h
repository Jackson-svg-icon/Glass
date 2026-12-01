/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_PLATFORM_H
#define NTASI_AIC3_PLATFORM_H

#include "aic3_csrt.h"
#include "aic_csrt_common.h"

/*
 * Host-side fixture for the currently captured J714s/T6050 AIC3 layout.
 * Firmware must ultimately populate the same ABI from the live ADT rather than
 * trusting this fixture on an unknown board or SoC revision.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_fixture(void);

/*
 * T8142 / J813 (M5 MacBook Air).  Every value below was read off the live
 * machine by m1n1's src/aic.c, which takes them from the ADT and from CAP0 /
 * MAXNUMIRQ on the controller itself -- see the per-field provenance in
 * aic3_platform.c.  Nothing here is inherited from T6050.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8142_fixture(void);

/*
 * J813's published-GSIV <-> physical-AIC-line aliases, in the order they must
 * appear in the CSRT's ALI2 tail.
 *
 * These MUST stay bit-identical to hv_aic_aliases_t8142[] in m1n1's
 * src/hv_aic_alias.c for as long as both exist. The two were written to the
 * same shape precisely so ownership of the translation could hand over from
 * the hypervisor to firmware without any number moving; a divergence would
 * deliver one device's interrupts under another's INTID, which presents as a
 * wedged machine rather than as an error.
 */
#define NTASI_AIC3_T8142_ALIAS_COUNT 3u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8142_aliases(size_t *count);

/*
 * T6031 / J516c (MacBook Pro 16" M3 Max, 16 cores). Provenance from live Aura
 * boot ("AIC3 with 1/2 dies, 2528/4096 IRQs, reg_size:40004, config:10000,
 * extintrcfg_stride:04a00, intmaskset_stride:04a00, intmaskclear_stride:04a00")
 * and live 27.2 J516c ADT (adt-collection live/27.2/t6031-j516c.txt).
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6031_fixture(void);

#define NTASI_AIC3_T6031_ALIAS_COUNT 7u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6031_aliases(size_t *count);

#endif
