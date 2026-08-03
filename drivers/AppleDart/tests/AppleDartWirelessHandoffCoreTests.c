/* SPDX-License-Identifier: MIT */
#include "../AppleDartWirelessHandoffCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CARVEOUT_BASE UINT64_C(0x10022004000)
#define TEST_DART_BASE UINT64_C(0x594000000)

static uint8_t carveout[NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE];

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-wireless-handoff: FAIL: %s\n", what);
        exit(1);
    }
}

static void write_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_u64le(uint8_t *p, uint64_t v)
{
    write_u32le(p, (uint32_t)(v & 0xffffffffu));
    write_u32le(p + 4, (uint32_t)(v >> 32));
}

/* Build a fully valid carveout for TEST_CARVEOUT_BASE/TEST_DART_BASE, mirroring
 * m1n1's wlan_publish_descriptor(). L1/MSI-L2 page contents are arbitrary
 * (this module only checks their CRC matches what the descriptor claims), so
 * fill them with a distinct non-zero pattern to prove the CRC is load-bearing
 * rather than trivially matching an all-zero buffer. */
static void build_valid_carveout(void)
{
    uint8_t *descriptor = carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET;
    uint32_t crc;
    size_t i;

    memset(carveout, 0, sizeof(carveout));
    for (i = 0; i < NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES; i++)
        carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET + i] = (uint8_t)(i * 3u + 1u);
    for (i = 0; i < NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES; i++)
        carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET + i] =
            (uint8_t)(i * 7u + 2u);

    write_u32le(descriptor + 0, NTASI_DART_WIRELESS_HANDOFF_SIGNATURE);
    write_u16le(descriptor + 4, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_VERSION);
    write_u16le(descriptor + 6, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE);
    write_u32le(descriptor + 8, NTASI_DART_WIRELESS_HANDOFF_FLAG_INSTALLED);
    write_u16le(descriptor + 12, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_SID);
    write_u16le(descriptor + 14, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_PAGE_SHIFT);
    write_u64le(descriptor + 16, TEST_CARVEOUT_BASE);
    write_u64le(descriptor + 24, NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE);
    write_u64le(descriptor + 32, TEST_CARVEOUT_BASE); /* guest_memory_top, informational */
    write_u64le(descriptor + 40,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE);
    write_u64le(descriptor + 48, TEST_DART_BASE);
    write_u64le(descriptor + 56,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET);
    write_u64le(descriptor + 64,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET);
    write_u64le(descriptor + 72,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET);

    crc = ntasi_dart_wireless_handoff_crc32(
        carveout + NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET,
        NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES);
    write_u32le(descriptor + 80, crc);
    crc = ntasi_dart_wireless_handoff_crc32(
        carveout + NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET,
        NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES);
    write_u32le(descriptor + 84, crc);
    write_u32le(descriptor + 88, 0u); /* descriptor_crc32 computed below */
    write_u32le(descriptor + 92, 0u); /* reserved */

    crc = ntasi_dart_wireless_handoff_crc32(
        descriptor, NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE);
    write_u32le(descriptor + 88, crc);
}

int main(void)
{
    struct ntasi_dart_wireless_handoff_descriptor decoded;
    uint8_t saved;
    int status;

    /* CRC32 sanity: known-answer test for the exact m1n1 algorithm
     * (poly 0xedb88320, bit-reversed, no lookup table). */
    check(ntasi_dart_wireless_handoff_crc32((const uint8_t *)"123456789", 9) ==
              0xcbf43926u,
          "CRC32 matches the standard CRC-32/ISO-HDLC check value");

    check(sizeof(struct ntasi_dart_wireless_handoff_descriptor) >= 96,
          "decoded struct is at least the wire size");

    build_valid_carveout();
    status = ntasi_dart_wireless_handoff_validate(
        carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE,
        &decoded);
    check(status == NTASI_DART_WIRELESS_HANDOFF_OK,
          "well-formed descriptor validates");
    check(decoded.reservation_base == TEST_CARVEOUT_BASE &&
              decoded.dart_base == TEST_DART_BASE &&
              decoded.sid == NTASI_DART_WIRELESS_HANDOFF_SID,
          "validated descriptor is returned to the caller");

    /* Argument/geometry rejections. */
    check(ntasi_dart_wireless_handoff_validate(NULL, sizeof(carveout),
                                               TEST_CARVEOUT_BASE,
                                               TEST_DART_BASE, NULL) ==
              NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT,
          "NULL carveout rejected");
    check(ntasi_dart_wireless_handoff_validate(carveout, sizeof(carveout) - 1,
                                               TEST_CARVEOUT_BASE,
                                               TEST_DART_BASE, NULL) ==
              NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT,
          "wrong carveout length rejected");
    check(ntasi_dart_wireless_handoff_validate(
              carveout, sizeof(carveout), TEST_CARVEOUT_BASE + 1u,
              TEST_DART_BASE, NULL) == NTASI_DART_WIRELESS_HANDOFF_ERR_ALIGN,
          "misaligned physical base rejected");

    /* Every field mismatch is reported with its own distinct status, and a
     * corrupted byte is always restored so later cases start clean. */
#define FIELD_CASE(_offset, _corrupt, _expected, _what)                      \
    do {                                                                     \
        saved = carveout[NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET +     \
                         (_offset)];                                        \
        carveout[NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + (_offset)] = \
            (uint8_t)(saved ^ (_corrupt));                                   \
        check(ntasi_dart_wireless_handoff_validate(                          \
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,            \
                  TEST_DART_BASE, NULL) == (_expected),                      \
              (_what));                                                      \
        carveout[NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + (_offset)] = \
            saved;                                                           \
    } while (0)

    FIELD_CASE(0, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_SIGNATURE,
               "bad signature rejected");
    FIELD_CASE(4, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_VERSION,
               "bad version rejected");
    FIELD_CASE(6, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_STRUCT_SIZE,
               "bad structure_size rejected");
    FIELD_CASE(8, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_FLAGS,
               "bad flags rejected");
    FIELD_CASE(12, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_SID,
               "bad sid rejected");
    FIELD_CASE(14, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_PAGE_SHIFT,
               "bad page_shift rejected");
    FIELD_CASE(92, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVED_FIELD,
               "nonzero reserved field rejected");
    FIELD_CASE(16, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_BASE,
               "reservation_base mismatch rejected");
    FIELD_CASE(24, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_SIZE,
               "reservation_size mismatch rejected");
    FIELD_CASE(56, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_L1_PHYSICAL,
               "l1_physical mismatch rejected");
    FIELD_CASE(64, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_PHYSICAL,
               "msi_l2_physical mismatch rejected");
    FIELD_CASE(72, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_PHYSICAL,
               "descriptor_physical mismatch rejected");
    FIELD_CASE(48, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_DART_BASE,
               "dart_base mismatch (cross-check against the DART register "
               "resource) rejected");
#undef FIELD_CASE

    /* physical_memory_top must cover the whole reservation. */
    {
        uint8_t *field =
            carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + 40;
        uint8_t save[8];

        memcpy(save, field, 8);
        write_u64le(field, TEST_CARVEOUT_BASE);
        check(ntasi_dart_wireless_handoff_validate(
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,
                  TEST_DART_BASE, NULL) ==
                  NTASI_DART_WIRELESS_HANDOFF_ERR_PHYSICAL_TOP,
              "physical_memory_top short of the reservation rejected");
        memcpy(field, save, 8);
    }

    /* CRC rejections: corrupt payload bytes without updating the CRC. */
    saved = carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET];
    carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET] ^= 0xffu;
    check(ntasi_dart_wireless_handoff_validate(
              carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE,
              NULL) == NTASI_DART_WIRELESS_HANDOFF_ERR_L1_CRC,
          "corrupted L1 page fails its CRC");
    carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET] = saved;

    saved = carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET];
    carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET] ^= 0xffu;
    check(ntasi_dart_wireless_handoff_validate(
              carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE,
              NULL) == NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_CRC,
          "corrupted MSI L2 page fails its CRC");
    carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET] = saved;

    /* Corrupting the descriptor CRC field itself must fail, including the
     * degenerate all-zero case (m1n1 never publishes a zero CRC). */
    {
        uint8_t *crc_field =
            carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + 88;
        uint8_t save[4];

        memcpy(save, crc_field, 4);
        write_u32le(crc_field, 0u);
        check(ntasi_dart_wireless_handoff_validate(
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,
                  TEST_DART_BASE, NULL) ==
                  NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC,
              "zero descriptor_crc32 rejected");
        memcpy(crc_field, save, 4);
        crc_field[0] = (uint8_t)(crc_field[0] ^ 0xffu);
        check(ntasi_dart_wireless_handoff_validate(
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,
                  TEST_DART_BASE, NULL) ==
                  NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC,
              "corrupted descriptor_crc32 rejected");
        memcpy(crc_field, save, 4);
    }

    /* Final re-check: the untouched buffer still validates, proving every
     * corruption above was fully restored. */
    status = ntasi_dart_wireless_handoff_validate(
        carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE, NULL);
    check(status == NTASI_DART_WIRELESS_HANDOFF_OK,
          "carveout still validates after every corruption case restored its byte");

    printf("apple-dart-wireless-handoff: descriptor ABI v2 validation passed\n");
    return 0;
}
