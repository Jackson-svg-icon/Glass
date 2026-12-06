/* SPDX-License-Identifier: MIT */
/*
 * AppleAdtCore.h - Minimal, zero-allocation Apple Device Tree (ADT) reader.
 *
 * Parses the live iBoot ADT preserved in Aura's identity-mapped RAM-LOW
 * window (default 0x100_05f1_4000, fallback 0x100_1c71_c000) to dynamically
 * discover iBoot-preloaded coprocessor firmware segment-ranges (__TEXT, __DATA),
 * DAPF windows, platform IDs, and factory wireless addresses without hardcoding
 * per-macOS-build physical offsets.
 */
#ifndef APPLE_ADT_CORE_H_
#define APPLE_ADT_CORE_H_

#include <stdint.h>
#include <stddef.h>

#define APPLE_ADT_AURA_EL2_PA        0x5300000000ULL
#define APPLE_ADT_MAP_BYTES          0x7C000u /* 496 KiB (J813 devtree_size) */
#define APPLE_ADT_MAP_BYTES_T6031    0x98000u /* 608 KiB (J516c devtree_size) */
#define APPLE_ADT_MAX_DAPF_RANGES    16u
#define APPLE_ADT_MAX_DEPTH          16u

typedef struct _APPLE_ADT_SEG {
    uint64_t Phys;
    uint64_t Iova;
    uint64_t Remap;
    uint32_t Size;
    uint32_t Flags;
} APPLE_ADT_SEG;

typedef struct _APPLE_ADT_DAPF_RANGE {
    uint64_t Start;
    uint64_t End;
    uint32_t R20;
    uint32_t R0;
    uint32_t R4;
    uint32_t Reserved;
} APPLE_ADT_DAPF_RANGE;

typedef struct _APPLE_ADT_INFO {
    uint32_t Valid;
    uint64_t AdtPhys;

    uint32_t AneFound;
    APPLE_ADT_SEG AneText;
    APPLE_ADT_SEG AneData;
    uint32_t AneType;

    uint32_t IspFound;
    APPLE_ADT_SEG IspText;
    APPLE_ADT_SEG IspData;
    uint32_t IspPlatformId;

    uint32_t AveFound;
    APPLE_ADT_SEG AveText;
    APPLE_ADT_SEG AveData;

    uint32_t AneDapfCount;
    APPLE_ADT_DAPF_RANGE AneDapf[APPLE_ADT_MAX_DAPF_RANGES];

    uint32_t IspDapfCount;
    APPLE_ADT_DAPF_RANGE IspDapf[APPLE_ADT_MAX_DAPF_RANGES];

    uint32_t BtMacValid;
    uint8_t BtMac[6];
    uint8_t WifiMacValid;
    uint8_t Pad0;
    uint8_t WifiMac[6];
    uint8_t Pad1[2];
} APPLE_ADT_INFO;

static __inline uint32_t
AppleAdtRd32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static __inline uint64_t
AppleAdtRd64(const uint8_t *p)
{
    return (uint64_t)AppleAdtRd32(p) | ((uint64_t)AppleAdtRd32(p + 4) << 32);
}

static __inline int
AppleAdtStrEq(const char *a, size_t maxA, const char *b)
{
    size_t i = 0;
    for (; i < maxA && b[i] != '\0'; ++i) {
        if (a[i] != b[i])
            return 0;
    }
    if (b[i] != '\0')
        return 0;
    return (i == maxA) || (a[i] == '\0');
}

static __inline void
AppleAdtParseSegRanges(const uint8_t *val, uint32_t len,
                       uint32_t *outFound, APPLE_ADT_SEG *outText, APPLE_ADT_SEG *outData)
{
    if (len < 64u || (len % 32u) != 0u)
        return;
    /* Record 0 = __TEXT, Record 1 = __DATA */
    outText->Phys  = AppleAdtRd64(val + 0);
    outText->Iova  = AppleAdtRd64(val + 8);
    outText->Remap = AppleAdtRd64(val + 16);
    outText->Size  = AppleAdtRd32(val + 24);
    outText->Flags = AppleAdtRd32(val + 28);

    outData->Phys  = AppleAdtRd64(val + 32);
    outData->Iova  = AppleAdtRd64(val + 40);
    outData->Remap = AppleAdtRd64(val + 48);
    outData->Size  = AppleAdtRd32(val + 56);
    outData->Flags = AppleAdtRd32(val + 60);

    if (outText->Phys != 0ULL && outText->Size != 0u &&
        outData->Phys != 0ULL && outData->Size != 0u) {
        *outFound = 1u;
    }
}

static __inline void
AppleAdtParseDapf(const uint8_t *val, uint32_t len,
                  uint32_t *outCount, APPLE_ADT_DAPF_RANGE *outRanges)
{
    /* Each ADT dapf-instance-0 record is 52 bytes (0x34):
     *   +0x00 u64 start, +0x08 u64 end, +0x10 u32 r20, ... */
    if (len == 0u || (len % 52u) != 0u)
        return;
    uint32_t n = len / 52u;
    if (n > APPLE_ADT_MAX_DAPF_RANGES)
        n = APPLE_ADT_MAX_DAPF_RANGES;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *r = val + i * 52u;
        outRanges[i].Start = AppleAdtRd64(r + 0);
        outRanges[i].End   = AppleAdtRd64(r + 8);
        outRanges[i].R20   = AppleAdtRd32(r + 16);
        outRanges[i].R4    = AppleAdtRd32(r + 24);
        outRanges[i].R0    = ((uint32_t)r[49] << 4) | (uint32_t)r[50];
        outRanges[i].Reserved = 0u;
    }
    *outCount = n;
}

typedef struct _APPLE_ADT_WALK_CTX {
    const uint8_t *Base;
    uint32_t Size;
    APPLE_ADT_INFO *Info;
    const char *Path[APPLE_ADT_MAX_DEPTH];
    uint32_t PathLen[APPLE_ADT_MAX_DEPTH];
} APPLE_ADT_WALK_CTX;

static int
AppleAdtWalkNode(APPLE_ADT_WALK_CTX *ctx, uint32_t *pos, uint32_t depth)
{
    if (depth >= APPLE_ADT_MAX_DEPTH || *pos + 8u > ctx->Size)
        return 0;

    uint32_t nProps = AppleAdtRd32(ctx->Base + *pos);
    uint32_t nChildren = AppleAdtRd32(ctx->Base + *pos + 4u);
    *pos += 8u;

    if (nProps > 512u || nChildren > 512u)
        return 0;

    /* Pass 1: find "name" property and remember property block start. */
    uint32_t propsStart = *pos;
    const char *nodeName = "";
    uint32_t nodeNameLen = 0;
    uint32_t cursor = propsStart;

    for (uint32_t i = 0; i < nProps; ++i) {
        if (cursor + 36u > ctx->Size)
            return 0;
        const char *pName = (const char *)(ctx->Base + cursor);
        uint32_t pSize = AppleAdtRd32(ctx->Base + cursor + 32u) & 0x7fffffffu;
        uint32_t pAligned = (pSize + 3u) & ~3u;
        if (pSize > ctx->Size || cursor + 36u + pAligned > ctx->Size)
            return 0;
        if (AppleAdtStrEq(pName, 32u, "name")) {
            nodeName = (const char *)(ctx->Base + cursor + 36u);
            nodeNameLen = pSize;
        }
        cursor += 36u + pAligned;
    }

    if (depth == 0u && !AppleAdtStrEq(nodeName, nodeNameLen, "device-tree"))
        return 0;

    ctx->Path[depth] = nodeName;
    ctx->PathLen[depth] = nodeNameLen;

    int isChosen = (depth == 1u && AppleAdtStrEq(nodeName, nodeNameLen, "chosen"));
    int inArmIo  = (depth >= 2u && AppleAdtStrEq(ctx->Path[1], ctx->PathLen[1], "arm-io"));
    int isAne    = inArmIo && (
        (depth == 2u && (AppleAdtStrEq(nodeName, nodeNameLen, "ane") ||
                         AppleAdtStrEq(nodeName, nodeNameLen, "ane0"))) ||
        (depth == 3u && (AppleAdtStrEq(ctx->Path[2], ctx->PathLen[2], "ane") ||
                         AppleAdtStrEq(ctx->Path[2], ctx->PathLen[2], "ane0"))));
    int isIsp    = inArmIo && (
        (depth == 2u && (AppleAdtStrEq(nodeName, nodeNameLen, "isp") ||
                         AppleAdtStrEq(nodeName, nodeNameLen, "isp0"))) ||
        (depth == 3u && (AppleAdtStrEq(ctx->Path[2], ctx->PathLen[2], "isp") ||
                         AppleAdtStrEq(ctx->Path[2], ctx->PathLen[2], "isp0"))));
    int isAve    = inArmIo && (
        (depth == 2u && (AppleAdtStrEq(nodeName, nodeNameLen, "ave") ||
                         AppleAdtStrEq(nodeName, nodeNameLen, "ave0"))) ||
        (depth == 3u && (AppleAdtStrEq(ctx->Path[2], ctx->PathLen[2], "ave") ||
                         AppleAdtStrEq(ctx->Path[2], ctx->PathLen[2], "ave0"))));
    int isDartAne = (inArmIo && depth == 2u &&
                     (AppleAdtStrEq(nodeName, nodeNameLen, "dart-ane") ||
                      AppleAdtStrEq(nodeName, nodeNameLen, "dart-ane0")));
    int isDartIsp = (inArmIo && depth == 2u &&
                     (AppleAdtStrEq(nodeName, nodeNameLen, "dart-isp") ||
                      AppleAdtStrEq(nodeName, nodeNameLen, "dart-isp0")));

    /* Pass 2: extract target properties. */
    if (isChosen || isAne || isIsp || isAve || isDartAne || isDartIsp) {
        uint32_t c2 = propsStart;
        for (uint32_t i = 0; i < nProps; ++i) {
            const char *pName = (const char *)(ctx->Base + c2);
            uint32_t rawSize = AppleAdtRd32(ctx->Base + c2 + 32u);
            uint32_t pSize = rawSize & 0x7fffffffu;
            uint32_t pAligned = (pSize + 3u) & ~3u;
            const uint8_t *val = ctx->Base + c2 + 36u;

            if (isChosen && pSize == 6u && (rawSize & 0x80000000u) == 0u) {
                uint8_t allZero = (uint8_t)(val[0] | val[1] | val[2] | val[3] | val[4] | val[5]);
                uint8_t allFf   = (uint8_t)(val[0] & val[1] & val[2] & val[3] & val[4] & val[5]);
                if (allZero != 0u && allFf != 0xffu) {
                    if (AppleAdtStrEq(pName, 32u, "mac-address-bluetooth0")) {
                        for (uint32_t b = 0; b < 6u; ++b) ctx->Info->BtMac[b] = val[b];
                        ctx->Info->BtMacValid = 1u;
                    } else if (AppleAdtStrEq(pName, 32u, "mac-address-wifi0")) {
                        for (uint32_t b = 0; b < 6u; ++b) ctx->Info->WifiMac[b] = val[b];
                        ctx->Info->WifiMacValid = 1u;
                    }
                }
            }
            if (isAne) {
                if (AppleAdtStrEq(pName, 32u, "segment-ranges") && !ctx->Info->AneFound) {
                    AppleAdtParseSegRanges(val, pSize, &ctx->Info->AneFound,
                                           &ctx->Info->AneText, &ctx->Info->AneData);
                } else if (AppleAdtStrEq(pName, 32u, "ane-type") && pSize >= 4u) {
                    ctx->Info->AneType = AppleAdtRd32(val);
                }
            }
            if (isIsp) {
                if (AppleAdtStrEq(pName, 32u, "segment-ranges") && !ctx->Info->IspFound) {
                    AppleAdtParseSegRanges(val, pSize, &ctx->Info->IspFound,
                                           &ctx->Info->IspText, &ctx->Info->IspData);
                } else if ((AppleAdtStrEq(pName, 32u, "platform-id") ||
                            AppleAdtStrEq(pName, 32u, "sensor-type")) && pSize >= 4u) {
                    ctx->Info->IspPlatformId = AppleAdtRd32(val);
                }
            }
            if (isAve) {
                if (AppleAdtStrEq(pName, 32u, "segment-ranges") && !ctx->Info->AveFound) {
                    AppleAdtParseSegRanges(val, pSize, &ctx->Info->AveFound,
                                           &ctx->Info->AveText, &ctx->Info->AveData);
                }
            }
            if (isDartAne && AppleAdtStrEq(pName, 32u, "dapf-instance-0")) {
                AppleAdtParseDapf(val, pSize, &ctx->Info->AneDapfCount, ctx->Info->AneDapf);
            }
            if (isDartIsp && AppleAdtStrEq(pName, 32u, "dapf-instance-0")) {
                AppleAdtParseDapf(val, pSize, &ctx->Info->IspDapfCount, ctx->Info->IspDapf);
            }
            c2 += 36u + pAligned;
        }
    }

    *pos = cursor;
    for (uint32_t i = 0; i < nChildren; ++i) {
        if (!AppleAdtWalkNode(ctx, pos, depth + 1u))
            return 0;
    }
    return 1;
}

static __inline int
AppleAdtParseBuffer(const uint8_t *buf, uint32_t size, uint64_t adtPhys, APPLE_ADT_INFO *info)
{
    APPLE_ADT_WALK_CTX ctx;
    uint32_t pos = 0;
    uint8_t *p = (uint8_t *)info;
    for (size_t i = 0; i < sizeof(*info); ++i)
        p[i] = 0;

    ctx.Base = buf;
    ctx.Size = size;
    ctx.Info = info;
    if (!AppleAdtWalkNode(&ctx, &pos, 0u))
        return 0;
    info->Valid = 1u;
    info->AdtPhys = adtPhys;
    return 1;
}

#endif /* APPLE_ADT_CORE_H_ */
