/* SPDX-License-Identifier: MIT */
#include "agx_hwdata_iomap.h"

/*
 * The T602x table, transcribed entry-for-entry from m1n1
 * proxyclient/m1n1/agx/initdata.py:97-125. Index order is load-bearing:
 * firmware indexes this array positionally, so an absent slot still occupies
 * its index and is emitted as all zeroes.
 *
 * `mcc_banks` is the only chip-id-dependent value (initdata.py:98):
 *     0x6020 -> 4, 0x6021 -> 8, 0x6022 -> 16
 * and multiplies the MCache entry's total size while range_size stays at one
 * bank (0xd8000).
 */

#define IOMAP_MCACHE_INDEX 11u
#define IOMAP_MCACHE_BANK_SIZE 0xd8000u

struct iomap_spec {
    uint64_t phys_addr;
    uint32_t size;
    uint32_t range_size;
    uint64_t readwrite;
    bool present;
    const char *name;
};

#define MAP(phys, size, range, rw, nm) \
    { (phys), (size), (range), (rw), true, (nm) }
#define GAP(nm) { 0, 0, 0, 0, false, (nm) }

static const struct iomap_spec kT602xTable[NTASI_AGX_IOMAP_MAX_ENTRIES] = {
    /*  0 */ MAP(0x404d00000ull, 0x144000u, 0x144000u, 1, "Fender"),
    /*  1 */ MAP(0x20e100000ull, 0x4000u, 0x4000u, 0, "AICTimer"),
    /*  2 */ MAP(0x28e106000ull, 0x4000u, 0x4000u, 1, "AICSWInt"),
    /*  3 */ MAP(0x404000000ull, 0x20000u, 0x20000u, 1, "RGX"),
    /*  4 */ GAP("UVD"),
    /*  5 */ GAP("unused"),
    /*  6 */ GAP("DisplayUnderrunWA"),
    /*  7 */ MAP(0x28e478000ull, 0x4000u, 0x4000u, 0,
                 "AnalogTempSensorControllerRegs"),
    /*  8 */ GAP("PMPDoorbell"),
    /*  9 */ MAP(0x404e08000ull, 0x8000u, 0x8000u, 1, "MetrologySensorRegs"),
    /* 10 */ GAP("GMGIFAFRegs"),
    /* 11 */ MAP(0x200000000ull, 0u /* filled from mcc_banks */,
                 IOMAP_MCACHE_BANK_SIZE, 1, "MCache"),
    /* 12 */ MAP(0x28e118000ull, 0x4000u, 0x4000u, 0, "AICBankedRegisters"),
    /* 13 */ GAP("PMGRScratch"),
    /* 14 */ GAP("NIA idle register die 0"),
    /* 15 */ GAP("NIA idle register die 1"),
    /* 16 */ GAP("CRE registers"),
    /* 17 */ GAP("Streaming codec registers"),
    /* 18 */ MAP(0x28e3d0000ull, 0x4000u, 0x4000u, 1, "unnamed_18"),
    /* 19 */ MAP(0x28e3c0000ull, 0x4000u, 0x4000u, 0, "unnamed_19"),
    /* 20 */ MAP(0x28e3d8000ull, 0x4000u, 0x4000u, 1, "unnamed_20"),
    /* 21 */ MAP(0x404eac000ull, 0x4000u, 0x4000u, 1, "unnamed_21"),
    /* 22 */ GAP("reserved_22"),
    /* 23 */ GAP("reserved_23"),
    /* 24 */ GAP("reserved_24"),
};

#undef MAP
#undef GAP

static bool chip_mcc_banks(uint32_t chip_id, uint32_t *out_banks)
{
    switch (chip_id) {
    case 0x6020u: *out_banks = 4u; return true;
    case 0x6021u: *out_banks = 8u; return true;
    case 0x6022u: *out_banks = 16u; return true;
    default: return false;
    }
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_entry_count(
    uint32_t fw_major, uint32_t fw_minor, uint32_t *out_count)
{
    if (out_count == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_count = 0;

    /*
     * m1n1 fw/agx/initdata.py:1067-1070. The version ladder there is
     * symbolic (V12_1 ... V13_5); mapped onto (major, minor) here.
     *
     * Anything below 12.1 or above 13.5 is outside the verified matrix and
     * fails closed rather than guessing an array length -- getting this
     * wrong silently corrupts every field after io_mappings in HwDataB.
     */
    if (fw_major == 12u) {
        if (fw_minor > 4u)
            return NTASI_AGX_IOMAP_ERR_FIRMWARE;
        *out_count = 0x14u;          /* V < V13_0B4 */
        return NTASI_AGX_IOMAP_OK;
    }

    if (fw_major == 13u) {
        if (fw_minor < 3u) {
            *out_count = 0x17u;      /* V13_0B4 <= V < V13_3 */
            return NTASI_AGX_IOMAP_OK;
        }
        if (fw_minor < 5u) {
            *out_count = 0x18u;      /* V13_3 <= V < V13_5B4 */
            return NTASI_AGX_IOMAP_OK;
        }
        if (fw_minor == 5u) {
            *out_count = 0x19u;      /* V >= V13_5B4 -- the J414s pin */
            return NTASI_AGX_IOMAP_OK;
        }
        return NTASI_AGX_IOMAP_ERR_FIRMWARE;
    }

    return NTASI_AGX_IOMAP_ERR_FIRMWARE;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_build(
    uint32_t chip_id, uint32_t fw_major, uint32_t fw_minor,
    struct ntasi_agx_iomap_entry *out, size_t capacity, uint32_t *out_count)
{
    enum ntasi_agx_iomap_status status;
    uint32_t count = 0;
    uint32_t banks = 0;
    uint32_t i;

    if (out == NULL || out_count == NULL || capacity == 0)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_count = 0;

    if (!chip_mcc_banks(chip_id, &banks))
        return NTASI_AGX_IOMAP_ERR_CHIP;

    status = ntasi_agx_iomap_entry_count(fw_major, fw_minor, &count);
    if (status != NTASI_AGX_IOMAP_OK)
        return status;

    if (count > NTASI_AGX_IOMAP_MAX_ENTRIES)
        return NTASI_AGX_IOMAP_ERR_FIRMWARE;
    if ((size_t)count > capacity)
        return NTASI_AGX_IOMAP_ERR_CAPACITY;

    for (i = 0; i < count; i++) {
        const struct iomap_spec *spec = &kT602xTable[i];

        out[i].phys_addr = spec->phys_addr;
        out[i].virt_addr = 0;   /* driver-owned; see header */
        out[i].size = spec->size;
        out[i].range_size = spec->range_size;
        out[i].readwrite = spec->readwrite;
        out[i].present = spec->present;
        out[i].name = spec->name;

        if (i == IOMAP_MCACHE_INDEX && spec->present)
            out[i].size = banks * IOMAP_MCACHE_BANK_SIZE;
    }

    *out_count = count;
    return NTASI_AGX_IOMAP_OK;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_map_request(
    const struct ntasi_agx_iomap_entry *entry, uint64_t *out_map_phys,
    uint64_t *out_map_size, uint64_t *out_va_offset)
{
    uint64_t offset;
    uint64_t length;

    if (entry == NULL || out_map_phys == NULL || out_map_size == NULL ||
        out_va_offset == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_map_phys = 0;
    *out_map_size = 0;
    *out_va_offset = 0;

    if (!entry->present || entry->size == 0)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    offset = entry->phys_addr & (NTASI_AGX_IOMAP_PAGE_SIZE - 1u);
    length = (uint64_t)entry->size + offset;

    /* Round the mapped length up to a whole 16 KiB page. */
    length = (length + (NTASI_AGX_IOMAP_PAGE_SIZE - 1u)) &
             ~(NTASI_AGX_IOMAP_PAGE_SIZE - 1u);

    *out_map_phys = entry->phys_addr - offset;
    *out_map_size = length;
    *out_va_offset = offset;
    return NTASI_AGX_IOMAP_OK;
}

const char *ntasi_agx_iomap_status_name(enum ntasi_agx_iomap_status status)
{
    switch (status) {
    case NTASI_AGX_IOMAP_OK: return "ok";
    case NTASI_AGX_IOMAP_ERR_ARGUMENT: return "invalid-argument";
    case NTASI_AGX_IOMAP_ERR_CHIP: return "unsupported-chip";
    case NTASI_AGX_IOMAP_ERR_FIRMWARE: return "unsupported-firmware";
    case NTASI_AGX_IOMAP_ERR_CAPACITY: return "insufficient-capacity";
    }
    return "unknown";
}
