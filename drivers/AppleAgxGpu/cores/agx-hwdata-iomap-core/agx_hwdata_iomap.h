/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_HWDATA_IOMAP_H
#define NTASI_AGX_HWDATA_IOMAP_H

/*
 * AGXHWDataB.io_mappings for T602x / G14X, built at runtime.
 *
 * ---------------------------------------------------------------------------
 * WHY THIS EXISTS
 * ---------------------------------------------------------------------------
 * AppleAgxGpu currently treats the three firmware "hardware data" structures
 * -- HwDataA, HwDataB and Globals -- as OPAQUE PRE-BUILT BLOBS that some
 * earlier boot stage is expected to have produced and handed over in DRAM:
 *
 *     cores/agx-initdata-core/agx_initdata.h:44
 *         "builder consumes m1n1/Asahi-generated HwDataA/HwDataB/Globals
 *          blobs rather than [building them]"
 *     cores/agx-initdata-core/agx_initdata.h:800
 *         "(HwDataA, HwDataB, Globals) remain opaque here and must be
 *          supplied as the [caller's buffers]"
 *
 * That design is what forces `_CRS` resources 5, 6 and 7 (hw_data_a,
 * hw_data_b, globals) to exist at all, and those three resources are exactly
 * why firmware refuses to publish NTAS0023. From the Mu decision record
 * (AcpiPlatformDxe/AcpiPlatform.c:551-558):
 *
 *     "in Asahi these three are not preboot carveouts at all. HwDataA/
 *      HwDataB/Globals are AGX initdata structures the GPU driver builds
 *      itself at runtime from the ADT power/perf tables; m1n1 only forwards
 *      those tables and never allocates a region. If AppleAgxGpu built them
 *      the same way, resources 5-7 would not need to exist and NTAS0023
 *      could be published today from resources 0-4 alone."
 *
 * This core is the first, fully-verifiable step of building them that way.
 * It supplies the one part of HwDataB that is pure per-SoC constant data:
 * the `io_mappings` array.
 *
 * ---------------------------------------------------------------------------
 * PROVENANCE  (all VERIFIED, read directly from the local m1n1 checkout)
 * ---------------------------------------------------------------------------
 * Reference: the sibling m1n1 fork (MIT), which implements the same
 * G13/G14/G14X firmware contract Asahi's drm/asahi implements.
 *
 *   - The 25-entry T602x table, verbatim:
 *       proxyclient/m1n1/agx/initdata.py:97-125  (`chip_id in (0x6020,
 *       0x6021, 0x6022)` branch of `build_iomappings`)
 *   - The per-entry wire ABI:
 *       proxyclient/m1n1/fw/agx/initdata.py:1013-1032  (`class IOMapping`)
 *         phys_addr u64 / virt_addr u64 / size u32 / range_size u32 /
 *         readwrite u64   -- 32 bytes, little-endian
 *   - The array length, which is firmware-version dependent:
 *       proxyclient/m1n1/fw/agx/initdata.py:1067-1070
 *         V <  V13_0B4              -> 0x14 entries
 *         V13_0B4 <= V < V13_3      -> 0x17 entries
 *         V13_3   <= V < V13_5B4    -> 0x18 entries
 *         V >= V13_5B4              -> 0x19 entries   <-- J414s pins 13.5
 *   - The page-alignment rule applied to every mapped range:
 *       proxyclient/m1n1/agx/initdata.py:10-14  (`iomap()` inner helper)
 *         off  = phys & 0x3fff
 *         map(phys - off, size + off)   at 16 KiB granularity
 *         virt_addr reported to firmware = allocated_va + off
 *   - That T6020 is G14X at all:
 *       proxyclient/m1n1/constructutils.py:805 (ladder ["G13","G14","G14X"])
 *       proxyclient/m1n1/constructutils.py:886 (soc_generation "H14" plus
 *       chip_id < 0x8000  =>  G14X)
 *
 * The `mcc_cnt` multiplier on the MCache entry is per-die-count and is the
 * only chip-id-dependent value in the table (initdata.py:98).
 *
 * ---------------------------------------------------------------------------
 * WHAT THIS CORE DOES NOT DO
 * ---------------------------------------------------------------------------
 * It does not allocate GPU virtual addresses and it does not touch the UAT.
 * `virt_addr` is deliberately left zero: only the driver owns the UAT and its
 * IO allocator. The caller walks the returned table, maps each present entry
 * through the UAT as Device memory, and writes the resulting VA back. See
 * `ntasi_agx_iomap_map_request()` for the exact alignment arithmetic that
 * mapping step must reproduce.
 *
 * Everything here is pure C11 with no OS headers, host-compilable and
 * host-tested, per the established cores/ pattern.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Wire layout of one AGX firmware IO mapping (m1n1 fw/agx/initdata.py:1019). */
#define NTASI_AGX_IOMAP_WIRE_SIZE 32u

/* Largest array any supported firmware version asks for (0x19). */
#define NTASI_AGX_IOMAP_MAX_ENTRIES 25u

/* 16 KiB is the AGX/UAT page size (m1n1 agx/__init__.py PAGE_SIZE = 0x4000). */
#define NTASI_AGX_IOMAP_PAGE_SIZE 0x4000ull

enum ntasi_agx_iomap_status {
    NTASI_AGX_IOMAP_OK = 0,
    NTASI_AGX_IOMAP_ERR_ARGUMENT,      /* NULL out pointer, zero capacity   */
    NTASI_AGX_IOMAP_ERR_CHIP,          /* chip id not in the verified set   */
    NTASI_AGX_IOMAP_ERR_FIRMWARE,      /* firmware version not supported    */
    NTASI_AGX_IOMAP_ERR_CAPACITY,      /* caller buffer too small           */
};

/*
 * One entry. `present` false means firmware expects an all-zero slot -- the
 * slot still occupies its index in the array and must be emitted.
 */
struct ntasi_agx_iomap_entry {
    uint64_t phys_addr;
    uint64_t virt_addr;   /* always 0 from this core; driver fills it in */
    uint32_t size;
    uint32_t range_size;  /* == size, except MCache where it is one bank */
    uint64_t readwrite;   /* 1 = RW, 0 = RO (m1n1 _MAPTYPE)             */
    bool present;
    const char *name;     /* static string, diagnostics only            */
};

/*
 * How many io_mappings entries the given firmware version wants.
 * Returns 0 and NTASI_AGX_IOMAP_ERR_FIRMWARE for versions outside the
 * verified matrix. `beta` distinguishes 13.5b4 from 13.5 release only where
 * m1n1 does; pass false when unknown, which selects the conservative bucket.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_entry_count(
    uint32_t fw_major, uint32_t fw_minor, uint32_t *out_count);

/*
 * Build the table for `chip_id` (0x6020 / 0x6021 / 0x6022) into `out`.
 *
 * `capacity` must be at least the count reported by
 * ntasi_agx_iomap_entry_count() for the same firmware version; on success
 * `*out_count` is set to that count and entries [0, *out_count) are written.
 *
 * Fails closed: any unrecognised chip id or firmware version writes nothing.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_build(
    uint32_t chip_id, uint32_t fw_major, uint32_t fw_minor,
    struct ntasi_agx_iomap_entry *out, size_t capacity, uint32_t *out_count);

/*
 * The page-aligned mapping request for one entry, reproducing m1n1's
 * `iomap()` arithmetic exactly.
 *
 *   *out_map_phys = phys & ~0x3fff
 *   *out_map_size = size + (phys & 0x3fff), rounded up to a 16 KiB multiple
 *   *out_va_offset = phys & 0x3fff
 *
 * After mapping `*out_map_size` bytes at `*out_map_phys` to some VA `base`,
 * the value firmware must be given is `base + *out_va_offset`.
 *
 * Returns NTASI_AGX_IOMAP_ERR_ARGUMENT for an absent entry or NULL outputs.
 *
 * NOTE ON m1n1 PARITY: m1n1 allocates `size + 0x4000 + off` bytes of VA and
 * maps `size + off`. The extra page is slack in its own allocator, not part
 * of the mapping, so it is not reproduced here; the mapped length is
 * identical.
 */
enum ntasi_agx_iomap_status ntasi_agx_iomap_map_request(
    const struct ntasi_agx_iomap_entry *entry, uint64_t *out_map_phys,
    uint64_t *out_map_size, uint64_t *out_va_offset);

/* Human-readable status, for logs. Never NULL. */
const char *ntasi_agx_iomap_status_name(enum ntasi_agx_iomap_status status);

#endif /* NTASI_AGX_HWDATA_IOMAP_H */
