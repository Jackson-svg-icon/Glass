/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static uint32_t
ReadLe32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void
TestOpenSequence(void)
{
    static const uint8_t ssid[] = "TestNet";
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
        0, ops, 8);

    CHECK(n == 5,
          "open-network sequence is infra,auth,wsec,wpa_auth,join (5 ops)");
    CHECK(ops[0].command == APPLE_BCM_WIFI_C_SET_INFRA &&
              ReadLe32(ops[0].payload) == 1,
          "op0 SET_INFRA=1");
    CHECK(ops[1].command == APPLE_BCM_WIFI_C_SET_AUTH &&
              ReadLe32(ops[1].payload) == 0,
          "op1 SET_AUTH=0 (open-system, even for WPA -- 4-way handshake "
          "does the real authentication)");
    CHECK(ops[2].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[2].payload) == 0,
          "op2 SET_WSEC=0 for an open network");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[3].payload, "wpa_auth") == 0 &&
              ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA_AUTH_DISABLED,
          "op3 wpa_auth iovar disabled for an open network");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "join") == 0,
          "op4 is the join iovar");
}

static void
TestWpa2PskSequence(void)
{
    static const uint8_t ssid[] = "HomeNetwork";
    static const uint8_t psk[] = "correcthorsebatterystaple";
    static const uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, bssid, 1, APPLE_BCM_WIFI_SECURITY_WPA2_PSK,
        psk, sizeof(psk) - 1, ops, 8);

    CHECK(n == 7,
          "wpa2-psk sequence is infra,auth,wsec,wpa_auth,sup_wpa,pmk,join "
          "(7 ops)");
    CHECK(ops[2].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[2].payload) == APPLE_BCM_WIFI_WSEC_AES_ENABLED,
          "op2 SET_WSEC enables AES for WPA2-PSK");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_VAR &&
              ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA2_AUTH_PSK,
          "op3 wpa_auth iovar set to WPA2_AUTH_PSK");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "sup_wpa") == 0,
          "op4 is the sup_wpa iovar (firmware supplicant offload)");
    CHECK(ops[5].command == APPLE_BCM_WIFI_C_SET_WSEC_PMK &&
              ops[5].payload_length == 132,
          "op5 is the direct SET_WSEC_PMK command with the fixed 132-byte "
          "brcmf_wsec_pmk_le layout");
    {
        uint16_t keyLen = (uint16_t)(ops[5].payload[0] | (ops[5].payload[1] << 8));
        CHECK(keyLen == sizeof(psk) - 1, "PMK key_len matches the PSK length");
        CHECK(memcmp(ops[5].payload + 4, psk, sizeof(psk) - 1) == 0,
              "PMK key bytes match the supplied PSK");
    }
    CHECK(ops[6].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[6].payload, "join") == 0,
          "op6 is the join iovar");
    {
        size_t joinNameLen = strlen("join") + 1;
        const uint8_t *body = ops[6].payload + joinNameLen;
        uint32_t ssidLen = ReadLe32(body);
        CHECK(ssidLen == sizeof(ssid) - 1, "join SSID length encoded");
        CHECK(memcmp(body + 4, ssid, sizeof(ssid) - 1) == 0,
              "join SSID bytes encoded");
        CHECK(memcmp(body + 4 + 32 + 1 + 16, bssid, 6) == 0,
              "join BSSID bytes encoded at the assoc_params offset");
    }
}

static void
TestWpa3SaeSequence(void)
{
    static const uint8_t ssid[] = "SecureNet";
    static const uint8_t psk[] = "a-strong-sae-password";
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA3_SAE,
        psk, sizeof(psk) - 1, ops, 8);

    CHECK(n == 6,
          "wpa3-sae sequence is infra,auth,wsec,wpa_auth,sae_password,join "
          "(6 ops)");
    CHECK(ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
              APPLE_BCM_WIFI_WPA3_AUTH_SAE_PSK,
          "op3 wpa_auth iovar set to WPA3_AUTH_SAE_PSK");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "sae_password") == 0,
          "op4 is the sae_password iovar");
}

static void
TestRejectsOverlongInputs(void)
{
    uint8_t bigSsid[64];
    uint8_t bigPsk[128];
    struct apple_bcm_wifi_iovar_op ops[8];

    memset(bigSsid, 'a', sizeof(bigSsid));
    memset(bigPsk, 'b', sizeof(bigPsk));

    CHECK(AppleBcmWifiBuildConnectSequence(bigSsid, sizeof(bigSsid), NULL, 0,
                                           APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
                                           0, ops, 8) == 0,
          "an over-length SSID is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(
              bigSsid, 4, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK, bigPsk,
              sizeof(bigPsk), ops, 8) == 0,
          "an over-length PSK is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(bigSsid, 4, NULL, 0,
                                           APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
                                           0, ops, 4) == 0,
          "too-small an Ops array is rejected");
}

static void
TestDisconnectOp(void)
{
    struct apple_bcm_wifi_iovar_op op;

    AppleBcmWifiBuildDisconnectOp(&op);
    CHECK(op.command == APPLE_BCM_WIFI_C_DISASSOC,
          "disconnect uses the direct DISASSOC command");
    CHECK(op.payload_length == 0, "disconnect carries no payload");
}

static void
FillEventHeader(uint8_t *buffer, uint32_t eventCode, uint32_t status)
{
    memset(buffer, 0, 80);
    buffer[19] = 0x00;
    buffer[20] = 0x10;
    buffer[21] = 0x18; /* Broadcom OUI */
    buffer[22] = 0x00;
    buffer[23] = 0x01; /* usr_subtype == BCMILCP_BCM_SUBTYPE_EVENT */
    buffer[28] = (uint8_t)(eventCode >> 24);
    buffer[29] = (uint8_t)(eventCode >> 16);
    buffer[30] = (uint8_t)(eventCode >> 8);
    buffer[31] = (uint8_t)(eventCode);
    buffer[32] = (uint8_t)(status >> 24);
    buffer[33] = (uint8_t)(status >> 16);
    buffer[34] = (uint8_t)(status >> 8);
    buffer[35] = (uint8_t)(status);
}

static void
TestEventParseLink(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK,
                    APPLE_BCM_WIFI_E_STATUS_SUCCESS);
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 1,
          "a well-formed LINK event parses");
    CHECK(event.event_code == APPLE_BCM_WIFI_EVENT_LINK,
          "event code decodes to LINK");
    CHECK(event.status == APPLE_BCM_WIFI_E_STATUS_SUCCESS,
          "event status decodes to SUCCESS");
}

static void
TestEventRejectsWrongOui(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    buffer[19] = 0x01; /* corrupt the OUI */
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a non-Broadcom OUI is rejected");
}

static void
TestEventRejectsTruncated(void)
{
    uint8_t buffer[40];
    struct apple_bcm_wifi_event event;

    memset(buffer, 0, sizeof(buffer));
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a buffer shorter than the fixed 72-byte header is rejected");
}

static void
TestEventRejectsOversizedDatalen(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    /* datalen field says more data follows than the buffer actually has. */
    buffer[47] = 0xff;
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a datalen exceeding the buffer is rejected");
}

int
main(void)
{
    TestOpenSequence();
    TestWpa2PskSequence();
    TestWpa3SaeSequence();
    TestRejectsOverlongInputs();
    TestDisconnectOp();
    TestEventParseLink();
    TestEventRejectsWrongOui();
    TestEventRejectsTruncated();
    TestEventRejectsOversizedDatalen();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiProtocolTests: all tests passed\n");
    return 0;
}
