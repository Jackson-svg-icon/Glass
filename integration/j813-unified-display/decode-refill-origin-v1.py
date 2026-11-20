#!/usr/bin/env python3
"""Decode AgxwJ813RefillOriginV1 (core/agxw_j813_refill_origin.h,
struct agxw_j813_refill_origin_v1) as JSON: where the copied snapshot refills
came from (0.20.3.0 origin counter, design r2 A7/E, with the coordinator's
layout ruling of 2026-11-19: 64-bit counts, 8-aligned, 48 bytes) and the
whole-frame map's counts (reviewer part 37 item 1). REG_BINARY on the device
driver key, written by the flip worker right after AgxwJ813SnapshotCopyV1, on
the same open key and only then (at most once a second while presents happen).

Layout, little-endian:
  0 magic 'J13O' 0x4f33314a   4 version 1   8 bytes 48   12 flushes (u32)
 16 set_address_copies (u64): refills copied for a flip whose flags carry
    AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS (DxgkDdiSetVidPnSourceAddress)
 24 blt_represent_copies (u64): every other copied refill (the blt re-present)
 32 whole_map_copies (u64): snapshot copies whose every piece was mapped whole
    (both callers of AgxwStandardSnapshotCopyLocked)
 40 whole_map_fallbacks (u64): pieces copied by 64 KiB spans instead (a NULL map)
Cross-check: AgxwJ813SnapshotCopyV1.copies == set_address_copies +
blt_represent_copies at every flush (flushes equal too).
usage: decode-refill-origin-v1.py <blob> [<AgxwJ813SnapshotCopyV1 blob>]"""
import json, struct, sys

MAGIC, VERSION, SIZE = 0x4F33314A, 1, 48
FORMAT = '<4I4Q'
V1_MAGIC, V1_SIZE, V1_FORMAT = 0x5333314A, 80, '<4I4Q8I'


def decode(blob):
    if len(blob) != SIZE or struct.calcsize(FORMAT) != SIZE:
        raise ValueError(f'{len(blob)} bytes, expected {SIZE}')
    f = struct.unpack(FORMAT, blob)
    if (f[0], f[1], f[2]) != (MAGIC, VERSION, SIZE):
        raise ValueError(f'header {f[0]:#x}/{f[1]}/{f[2]}')
    return {'version': f[1], 'flushes': f[3], 'set_address_copies': f[4], 'blt_represent_copies': f[5],
            'whole_map_copies': f[6], 'whole_map_fallbacks': f[7]}


def cross_check(origin, v1_blob):
    """V1's copies and flushes against the origin record written beside it."""
    if len(v1_blob) != V1_SIZE:
        raise ValueError(f'V1: {len(v1_blob)} bytes, expected {V1_SIZE}')
    v = struct.unpack(V1_FORMAT, v1_blob)
    if v[0] != V1_MAGIC:
        raise ValueError(f'V1 magic {v[0]:#x}')
    return {'v1_copies': v[4], 'v1_flushes': v[3],
            'copies_match': v[4] == origin['set_address_copies'] + origin['blt_represent_copies'],
            'flushes_match': v[3] == origin['flushes']}


if __name__ == '__main__':
    d = decode(open(sys.argv[1], 'rb').read())
    if len(sys.argv) > 2:
        d['cross_check'] = cross_check(d, open(sys.argv[2], 'rb').read())
    print(json.dumps(d, indent=1))
