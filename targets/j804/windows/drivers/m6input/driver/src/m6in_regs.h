/* SPDX-License-Identifier: MIT */
/*
 * m6in_regs.h: the carrier-emulated m6input MMIO page, contract v1.0
 * (docs/DEVICE.md). IPA 0xF50000000, 16 KiB, every access
 * trapped by the carrier. 32- and 64-bit aligned single-register accesses
 * only (ESR.ISV = 1): no LDP/STP, no writeback addressing.
 * Shared with the carrier as a contract.
 */
#ifndef M6IN_REGS_H
#define M6IN_REGS_H

#define M6IN_PAGE_IPA 0xF50000000ULL
#define M6IN_PAGE_SIZE 0x4000u
#define M6IN_GSIV 991u

#define M6IN_REG_ID 0x000u /* RO "M6IN" */
#define M6IN_REG_VERSION 0x004u /* RO major << 16 | minor */
#define M6IN_REG_FEATURES 0x008u /* RO */
#define M6IN_REG_CTRL 0x00Cu /* RW */
#define M6IN_REG_STATUS 0x010u /* RO */
#define M6IN_REG_IRQ_STATUS 0x014u /* RO bit 0 = line level */
#define M6IN_REG_SEQ 0x018u /* RO */
#define M6IN_REG_DROPPED 0x01Cu /* RO */
#define M6IN_REG_POP 0x020u /* WO write 1 */
#define M6IN_REG_REPORT_LEN 0x024u /* RO len[7:0] id[15:8] */
#define M6IN_REG_OUT_LEN 0x040u /* WO len[7:0] id[15:8] FEATURE[31] */
#define M6IN_REG_OUT_DATA 0x080u /* WO 64 bytes */
#define M6IN_REG_REPORT 0x100u /* RO 64 bytes */
#define M6IN_REG_STATS 0x180u /* RO 64 bytes */

#define M6IN_ID_VALUE 0x4E49364Du /* "M6IN" little-endian */
#define M6IN_VERSION_MAJOR 1u

#define M6IN_FEAT_KBD (1u << 0)
#define M6IN_FEAT_ABS (1u << 1)
#define M6IN_FEAT_REL (1u << 2)
#define M6IN_FEAT_CONSUMER (1u << 3)
#define M6IN_FEAT_PTP (1u << 4)
#define M6IN_FEAT_SRC_HOST (1u << 16)
#define M6IN_FEAT_SRC_KBD (1u << 17)
#define M6IN_FEAT_SRC_TP (1u << 18)

#define M6IN_CTRL_ENABLE (1u << 0)
#define M6IN_CTRL_IRQ_EN (1u << 1)
#define M6IN_CTRL_PTP_MODE (1u << 2)
#define M6IN_CTRL_RESET (1u << 31)

#define M6IN_STATUS_PENDING (1u << 0)
#define M6IN_STATUS_OVERFLOW (1u << 1)

#define M6IN_OUT_FEATURE (1u << 31)

#endif
