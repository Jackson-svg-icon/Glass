/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_RING_H
#define APPLE_BCM_RING_H

#include <stddef.h>
#include <stdint.h>

typedef struct _APPLE_BCM_RING {
    uint8_t *Buffer;
    uint16_t Depth;
    uint16_t ItemSize;
    uint16_t Read;
    uint16_t Write;
} APPLE_BCM_RING;

int AppleBcmRingInitialize(APPLE_BCM_RING *Ring, void *Buffer,
                           uint16_t Depth, uint16_t ItemSize);
uint16_t AppleBcmRingReadable(const APPLE_BCM_RING *Ring);
uint16_t AppleBcmRingWritable(const APPLE_BCM_RING *Ring);
void *AppleBcmRingReserveWrite(APPLE_BCM_RING *Ring);
const void *AppleBcmRingPeekRead(const APPLE_BCM_RING *Ring);
int AppleBcmRingConsume(APPLE_BCM_RING *Ring);

#endif
