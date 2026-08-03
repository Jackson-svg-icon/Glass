/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_SCAN_CORE_H
#define APPLE_BCM_WIFI_SCAN_CORE_H

#include "AppleBcmWifiCore.h"

/*
 * ---------------------------------------------------------------------
 * E-SCAN: request construction, result decode, and the 802.11 frame
 * synthesis WDI needs on top of it.
 *
 * This module is the same shape as AppleBcmWifiCore: pure C11, freestanding,
 * no allocation, no kernel headers, everything decidable on the host. It
 * never touches a ring or a device -- it turns a portable scan request into
 * the exact byte payload brcmf_fil_iovar_data_set(ifp, "escan", ...) sends,
 * and turns an escan result event payload back into a portable BSS record.
 *
 * WHICH REFERENCE. All wire layouts are cited from the Asahi brcmfmac tree
 * in the Asahi brcmfmac drivers/net/wireless/ source tree
 * broadcom/brcm80211/. That tree has refactored mainline's monolithic
 * brcmf_escan_prep() into a per-version handler table in scan_param.c
 * (brcmf_scan_param_setup_for_version, scan_param.c:421-451), so the function
 * this module mirrors byte-for-byte is
 * brcmf_scan_param_get_prepped_struct_v1() (scan_param.c:102-172) wrapped in
 * the escan header written by brcmf_run_escan() (cfg80211.c:1098-1150).
 *
 * WHY VERSION 1. brcmf_escan_params_le carries a UNION of four scan-parameter
 * layouts (fwil_types.h:566-576) and the firmware picks which one it wants;
 * the driver announces its choice in escan_params_le.version, which
 * brcmf_run_escan takes from drvr->scan_param_handler.version (cfg80211.c:1135
 * -- and the handler is installed from the firmware's advertised scan version,
 * scan_param.c:421-451). This module implements version 1 only:
 * BRCMF_ESCAN_REQ_VERSION (fwil_types.h:81) with struct brcmf_scan_params_le
 * (fwil_types.h:405-439). v1 is the universally-supported baseline -- it is
 * the only layout with no `version` field of its own, i.e. the one the
 * firmware falls back to -- and BCM4388's advertised scan version has NOT been
 * read off the live part yet. When it is, and if it is 2/3/4, this module
 * needs a sibling builder rather than an edit: the v2+ layouts insert
 * version/length at the front and are NOT supersets of v1.
 * ---------------------------------------------------------------------
 */

/*
 * ---------------------------------------------------------------------
 * A. The escan request.
 * ---------------------------------------------------------------------
 */

/* fwil_types.h:81, BRCMF_ESCAN_REQ_VERSION. */
#define APPLE_BCM_WIFI_ESCAN_VERSION 1u

/* cfg80211.h:52-54, WL_ESCAN_ACTION_{START,CONTINUE,ABORT}. */
#define APPLE_BCM_WIFI_ESCAN_ACTION_START 1u
#define APPLE_BCM_WIFI_ESCAN_ACTION_CONTINUE 2u
#define APPLE_BCM_WIFI_ESCAN_ACTION_ABORT 3u

/* fwil_types.h:80, DOT11_BSSTYPE_ANY -- what
 * brcmf_scan_param_set_defaults() writes (scan_param.c:20). */
#define APPLE_BCM_WIFI_DOT11_BSSTYPE_ANY 2u

/* fwil_types.h:60-62, BRCMF_SCANTYPE_{DEFAULT,ACTIVE,PASSIVE}. */
#define APPLE_BCM_WIFI_SCANTYPE_ACTIVE 0u
#define APPLE_BCM_WIFI_SCANTYPE_PASSIVE 1u
#define APPLE_BCM_WIFI_SCANTYPE_DEFAULT 0xffu

/* fwil_types.h:56-57, BRCMF_SCAN_PARAMS_COUNT_MASK /
 * BRCMF_SCAN_PARAMS_NSSID_SHIFT. channel_num packs the SSID count in the
 * high 16 bits and the channel count in the low 16 (scan_param.c:167-169,
 * and the field's own comment at fwil_types.h:422-437). */
#define APPLE_BCM_WIFI_SCAN_COUNT_MASK 0x0000ffffu
#define APPLE_BCM_WIFI_SCAN_NSSID_SHIFT 16u

/*
 * Byte offsets inside the escan payload. The union in
 * brcmf_escan_params_le (fwil_types.h:566-576) has 4-byte alignment (every
 * member's first field is __le16 or __le32), so the scan parameters begin at
 * offset 8 for every version -- which is exactly what brcmf_run_escan relies
 * on when it sizes the buffer as
 * `struct_size + offsetof(struct brcmf_escan_params_le, params_v4_le)`
 * (cfg80211.c:1116-1117) yet memcpy()s a v1/v2/v3 body into it.
 *
 *   +0   __le32 version                      fwil_types.h:567
 *   +4   __le16 action                       fwil_types.h:568
 *   +6   __le16 sync_id                      fwil_types.h:569
 *   +8   params.ssid_le.SSID_len   __le32    fwil_types.h:406,395
 *   +12  params.ssid_le.SSID[32]             fwil_types.h:406,396
 *   +44  params.bssid[6]                     fwil_types.h:407
 *   +50  params.bss_type            s8       fwil_types.h:408
 *   +51  params.scan_type           u8       fwil_types.h:411
 *   +52  params.nprobes            __le32    fwil_types.h:412
 *   +56  params.active_time        __le32    fwil_types.h:413
 *   +60  params.passive_time       __le32    fwil_types.h:416
 *   +64  params.home_time          __le32    fwil_types.h:419
 *   +68  params.channel_num        __le32    fwil_types.h:422
 *   +72  params.channel_list[]     __le16    fwil_types.h:438
 *   +roundup(72 + 2*nchannels, 4)  brcmf_ssid_le[nssids], 36 bytes each
 *
 * The 4-byte round-up between the channel list and the SSID array is the
 * "aligned for s32 (4 bytes) meaning an odd channel count implies a 2-byte
 * pad" rule stated in fwil_types.h:429-433 and implemented at
 * scan_param.c:140 (length) and scan_param.c:153-156 (write offset).
 */
#define APPLE_BCM_WIFI_ESCAN_HEADER_BYTES 8u
#define APPLE_BCM_WIFI_SCAN_PARAMS_FIXED_BYTES 64u
#define APPLE_BCM_WIFI_ESCAN_CHANNEL_LIST_OFFSET \
    (APPLE_BCM_WIFI_ESCAN_HEADER_BYTES + APPLE_BCM_WIFI_SCAN_PARAMS_FIXED_BYTES)
/* sizeof(struct brcmf_ssid_le), fwil_types.h:394-397: __le32 + 32 bytes. */
#define APPLE_BCM_WIFI_SSID_LE_BYTES 36u

#define APPLE_BCM_WIFI_SCAN_MAX_SSIDS 4u
#define APPLE_BCM_WIFI_SCAN_MAX_CHANNELS 64u

/* Largest payload AppleBcmWifiBuildEscanRequest can produce: the fixed 72
 * bytes, a full 64-entry channel list (already 4-aligned), and four SSID
 * entries. Callers size their staging buffer with this. */
#define APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES                     \
    (APPLE_BCM_WIFI_ESCAN_CHANNEL_LIST_OFFSET +                    \
     (2u * APPLE_BCM_WIFI_SCAN_MAX_CHANNELS) +                     \
     (APPLE_BCM_WIFI_SSID_LE_BYTES * APPLE_BCM_WIFI_SCAN_MAX_SSIDS))

/* The abort payload is the fixed portion plus a single sentinel chanspec. */
#define APPLE_BCM_WIFI_ESCAN_ABORT_BYTES \
    (APPLE_BCM_WIFI_ESCAN_CHANNEL_LIST_OFFSET + 2u)

struct apple_bcm_wifi_scan_request {
    uint32_t sync_id;           /* echoed back in escan results */
    uint8_t  bssid[6];          /* all-zero or ff:ff:.. => wildcard */
    uint8_t  active;            /* 1 = active scan, 0 = passive */
    uint8_t  ssid_count;
    struct { uint8_t length; uint8_t ssid[32]; }
        ssids[APPLE_BCM_WIFI_SCAN_MAX_SSIDS];
    uint16_t channel_count;     /* 0 => firmware default (all channels) */
    uint16_t channels[APPLE_BCM_WIFI_SCAN_MAX_CHANNELS]; /* chanspecs */
};

/*
 * Builds the payload for the "escan" iovar (BRCMF_C_SET_VAR, name "escan"),
 * i.e. the brcmf_escan_params_le the firmware expects. Returns the number of
 * bytes written into Buffer, or 0 if the request is invalid or does not fit.
 *
 * This deliberately does NOT return an apple_bcm_wifi_iovar_op: an escan
 * payload for even one channel is 72 bytes of parameters plus the iovar name,
 * and a four-SSID/64-channel request is 344 -- well past
 * APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD (160). The caller frames it as
 * "escan\0" + this buffer into its own DMA staging area.
 *
 * TWO DELIBERATE DIVERGENCES FROM scan_param.c:102-172, both because this
 * driver's caller knows things cfg80211 expresses differently:
 *
 * (1) scan_type comes from Request->active, not from the SSID count.
 *     Upstream infers it -- `n_ssids > 0` means ACTIVE, otherwise PASSIVE
 *     (scan_param.c:161-163) -- because nl80211 has no separate flag. WDI
 *     does, and conflating the two would make every wildcard scan passive,
 *     which is a several-second regression in scan latency on a quiet band.
 *
 * (2) The fixed ssid_le at +8 is always left zero, exactly as upstream leaves
 *     it (brcmf_scan_param_set_defaults never touches it, scan_param.c:14-26,
 *     and the kzalloc at scan_param.c:116 is what makes it zero). Per
 *     fwil_types.h:434-436 the firmware ignores it whenever the SSID count is
 *     non-zero, and treats it as a single SSID when the count is zero -- so
 *     zero there is precisely "wildcard", which is what a zero ssid_count
 *     means here.
 */
size_t AppleBcmWifiBuildEscanRequest(
    const struct apple_bcm_wifi_scan_request *Request,
    uint8_t *Buffer, size_t BufferCapacity);

/*
 * Builds the abort form: the same escan framing with action
 * WL_ESCAN_ACTION_ABORT, default scan parameters, channel_num == 1 and a
 * single channel_list[0] == 0xffff sentinel. Returns bytes written, or 0.
 *
 * CAVEAT, RECORDED RATHER THAN HIDDEN. WL_ESCAN_ACTION_ABORT is defined at
 * cfg80211.h:54 and is not used anywhere in this reference tree. What
 * brcmfmac actually issues to stop a scan is the SAME parameter block sent as
 * a direct BRCMF_C_SCAN command rather than as the "escan" iovar
 * (brcmf_notify_escan_complete's fw_abort path, cfg80211.c:868-881, feeding it
 * the request==NULL output of scan_param.c:126-131). The bytes after the
 * 8-byte escan header are identical between the two, so a caller that finds
 * the iovar form rejected can resend Buffer + 8 as BRCMF_C_SCAN without
 * rebuilding anything.
 *
 * One arithmetic detail is taken from v2 rather than v1 on purpose: the v1
 * abort path writes channel_list[0] but reports `*struct_size = length` with
 * length still at offsetof(channel_list) (scan_param.c:126-131 vs :114), so
 * the sentinel it just wrote falls outside the length it hands to
 * brcmf_fil_cmd_data_set. Every later version adds `length += sizeof(u16)`
 * first (e.g. scan_param.c:202). A truncated sentinel is the whole abort, so
 * this follows v2: the returned length includes the sentinel.
 */
size_t AppleBcmWifiBuildEscanAbort(uint32_t SyncId, uint8_t *Buffer,
                                   size_t BufferCapacity);

/*
 * ---------------------------------------------------------------------
 * B. Chanspecs.
 *
 * A chanspec is one u16 holding channel number, band, bandwidth and control
 * sideband. There are two incompatible encodings; brcmu_d11_attach()
 * (d11.c:263-272) selects between them by the firmware's io_type. BCM4388 is
 * an 802.11ax part, so it is BRCMU_D11AC_IOTYPE and this module implements
 * only the "new"/d11ac (v2) layout, brcmu_d11.h:51-105:
 *
 *   bits 0-7   channel number      BRCMU_CHSPEC_CH_MASK    0x00ff
 *   bits 8-10  control sideband    BRCMU_CHSPEC_D11AC_SB_MASK  0x0700
 *   bits 11-13 bandwidth           BRCMU_CHSPEC_D11AC_BW_MASK  0x3800
 *   bits 14-15 band                BRCMU_CHSPEC_D11AC_BND_MASK 0xc000
 *
 * The d11n layout (brcmu_d11.h:30-49) puts bandwidth at 0x0c00 and the band
 * at 0x3000, so the two are not merely different -- they overlap. Feeding a
 * d11n chanspec to this decoder yields a confidently wrong answer, which is
 * why the encoder here only ever emits d11ac.
 * ---------------------------------------------------------------------
 */

/* brcmu_d11.h:23-24. */
#define APPLE_BCM_WIFI_CHSPEC_CHAN_MASK 0x00ffu
/* brcmu_d11.h:56-57. */
#define APPLE_BCM_WIFI_CHSPEC_SB_MASK 0x0700u
#define APPLE_BCM_WIFI_CHSPEC_SB_SHIFT 8u
/* brcmu_d11.h:91-99. */
#define APPLE_BCM_WIFI_CHSPEC_BW_MASK 0x3800u
#define APPLE_BCM_WIFI_CHSPEC_BW_20 0x1000u
#define APPLE_BCM_WIFI_CHSPEC_BW_40 0x1800u
#define APPLE_BCM_WIFI_CHSPEC_BW_80 0x2000u
#define APPLE_BCM_WIFI_CHSPEC_BW_160 0x2800u
/* brcmu_d11.h:100-105. */
#define APPLE_BCM_WIFI_CHSPEC_BAND_MASK 0xc000u
#define APPLE_BCM_WIFI_CHSPEC_BAND_2G 0x0000u
#define APPLE_BCM_WIFI_CHSPEC_BAND_6G 0x4000u
#define APPLE_BCM_WIFI_CHSPEC_BAND_4G 0x8000u
#define APPLE_BCM_WIFI_CHSPEC_BAND_5G 0xc000u

/*
 * Encodes a 20 MHz chanspec, mirroring channel_to_chanspec() (cfg80211.c:415
 * -426) which is what the scan path itself uses to fill channel_list
 * (scan_param.c:34-38): band from the caller, chnum from the channel,
 * bw fixed at BRCMU_CHAN_BW_20, then brcmu_d11ac_encchspec() (d11.c:77-104).
 *
 * The sideband is zero for a 20 MHz channel: encchspec forces
 * `sb = BRCMU_CHAN_SB_L` when bw is 20 (d11.c:79-80) and BRCMU_CHAN_SB_L is
 * BRCMU_CHAN_SB_LLL == 0 (brcmu_d11.h:121,129).
 *
 * BandGhz is 2, 5 or 6. Returns 0 for anything it cannot encode -- 0 is not a
 * legal chanspec here (it would mean channel 0), so it is a safe sentinel.
 */
uint16_t AppleBcmWifiChanspecFromChannel(uint32_t ChannelNumber,
                                          uint32_t BandGhz /* 2 or 5 or 6 */);

/*
 * Decodes a d11ac chanspec into its PRIMARY (control) channel number, band in
 * GHz and width in MHz. Port of brcmu_d11ac_decchspec() (d11.c:150-261): the
 * channel field holds the CENTRE channel, and the control channel is recovered
 * by stepping away from it by the sideband, in units of 5 MHz per channel
 * number (CH_10MHZ_APART == 2 ... CH_70MHZ_APART == 14, brcmu_wifi.h:21-25).
 *
 * Returns 1 on success. Returns 0 -- writing NOTHING through the out pointers
 * -- for an unrepresentable chanspec: an unhandled bandwidth code (10 MHz,
 * 80+80 and 320 MHz all fall here, matching decchspec's WARN_ONCE default at
 * d11.c:237-243), the reserved 4G band code, channel 0, or a sideband that
 * would push the control channel below 1. Upstream WARNs and carries on with
 * a half-decoded struct; this refuses instead, because the value feeds a
 * frequency computation that a caller would otherwise report to WDI.
 *
 * Any of ChannelNumber/BandGhz/WidthMhz may be NULL.
 */
int AppleBcmWifiChanspecDecode(uint16_t Chanspec, uint32_t *ChannelNumber,
                               uint32_t *BandGhz, uint32_t *WidthMhz);

/*
 * Port of ieee80211_channel_to_frequency() (linux net/wireless/util.c) for
 * the three bands brcmfmac maps at cfg80211.c:3250-3257:
 *
 *   2.4 GHz: channel 14 => 2484, channels 1-13 => 2407 + 5 * channel
 *   5 GHz:   channels 182-196 => 4000 + 5 * channel, else 5000 + 5 * channel
 *   6 GHz:   channel 2 => 5935, channels 1-233 => 5950 + 5 * channel
 *
 * Returns 0 for a channel/band pair with no frequency, which is exactly the
 * condition brcmf_inform_single_bss treats as "skip this BSS rather than OOPS"
 * (cfg80211.c:3258-3269).
 */
uint32_t AppleBcmWifiChannelToFrequencyMhz(uint32_t ChannelNumber,
                                           uint32_t BandGhz);

/*
 * ---------------------------------------------------------------------
 * C. Escan results.
 *
 * The caller passes the MSG_WL_EVENT payload -- the bytes AFTER the 72-byte
 * brcm event framing that AppleBcmWifiParseEvent() decodes, i.e. what
 * brcmfmac hands its handler as `void *data` with `e->datalen` bytes
 * (brcmf_cfg80211_escan_handler, cfg80211.c:3532-3534).
 *
 * Layout, struct brcmf_escan_result_le (fwil_types.h:578-584):
 *   +0   __le32 buflen
 *   +4   __le32 version
 *   +8   __le16 sync_id
 *   +10  __le16 bss_count
 *   +12  struct brcmf_bss_info_le bss_info_le[]
 * The 12 is WL_ESCAN_RESULTS_FIXED_SIZE (fwil_types.h:586-587).
 *
 * And struct brcmf_bss_info_le (fwil_types.h:323-385), whose first 128 bytes
 * are stable across every firmware generation this part could run because
 * every field added since 802.11n was APPENDED after SNR:
 *   +0   __le32 version           fwil_types.h:324
 *   +4   __le32 length            fwil_types.h:325   (record size incl. IEs)
 *   +8   u8     BSSID[6]          fwil_types.h:328
 *   +14  __le16 beacon_period     fwil_types.h:329
 *   +16  __le16 capability        fwil_types.h:330
 *   +18  u8     SSID_len          fwil_types.h:331
 *   +19  u8     SSID[32]          fwil_types.h:332
 *   +51  u8     bcnflags          fwil_types.h:333
 *   +52  rateset { __le32 count; u8 rates[16]; }   fwil_types.h:334-337
 *   +72  __le16 chanspec          fwil_types.h:338
 *   +74  __le16 atim_window       fwil_types.h:339
 *   +76  u8     dtim_period       fwil_types.h:340
 *   +77  u8     accessnet         fwil_types.h:341
 *   +78  __le16 RSSI              fwil_types.h:342   (signed, dBm)
 *   +80  s8     phy_noise         fwil_types.h:343
 *   +81  u8     n_cap, he_cap, load            fwil_types.h:345-347
 *   +84  __le32 nbss_cap          fwil_types.h:349
 *   +88  u8     ctl_ch            fwil_types.h:350
 *   +89  u8     reserved1[3]      fwil_types.h:351
 *   +92  __le16 vht_rxmcsmap, vht_txmcsmap      fwil_types.h:352-353
 *   +96  u8     flags, vht_cap, reserved2[2]   fwil_types.h:354-356
 *   +100 u8     basic_mcs[16]     fwil_types.h:357 (BRCMF_MCSSET_LEN, :172)
 *   +116 __le16 ie_offset         fwil_types.h:359
 *   +118 u8     reserved3[2]      fwil_types.h:360
 *   +120 __le32 ie_length         fwil_types.h:361
 *   +124 __le16 SNR               fwil_types.h:362
 *
 * The rateset at +52 needs the 4-byte alignment its __le32 count demands, so
 * it starts at 52 and not 51; that single pad byte after bcnflags is where a
 * hand-counted layout goes wrong, and it shifts EVERY field after it.
 *
 * The IEs are NOT at a fixed offset. ie_offset is relative to the start of
 * the bss_info record and reflects the FIRMWARE's idea of its own fixed size,
 * which is generally larger than 128 and is not knowable from the host. That
 * is the whole point of fwil_types.h:319-322's "Applications MUST CHECK
 * ie_offset field and length field".
 * ---------------------------------------------------------------------
 */

/* WL_ESCAN_RESULTS_FIXED_SIZE, fwil_types.h:586-587. */
#define APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES 12u

/* How much of a brcmf_bss_info_le this parser must be able to read before it
 * can trust anything: through the end of SNR at +126, rounded to the +128
 * boundary where the post-802.11n appendix begins. */
#define APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED 128u

/* cfg80211.h:49, BRCMF_ESCAN_BUF_SIZE -- upstream's own upper bound on a
 * reported buflen (checked at cfg80211.c:3570-3576). */
#define APPLE_BCM_WIFI_ESCAN_BUF_MAX 65000u

/* cfg80211.h:23, WL_BSS_INFO_MAX -- upstream's upper bound on one record
 * (brcmf_inform_single_bss, cfg80211.c:3237-3240). */
#define APPLE_BCM_WIFI_BSS_INFO_MAX 2048u

/* IEEE 802.11 capability information, "Privacy" bit. */
#define APPLE_BCM_WIFI_CAPABILITY_PRIVACY 0x0010u
#define APPLE_BCM_WIFI_CAPABILITY_IBSS 0x0002u

struct apple_bcm_wifi_bss {
    uint8_t  bssid[6];
    uint8_t  ssid[32];
    uint8_t  ssid_length;
    int32_t  rssi_dbm;
    uint16_t beacon_interval;
    uint16_t capability;
    uint16_t chanspec;
    uint32_t channel_number;
    uint32_t band_ghz;
    uint32_t frequency_mhz;
    uint16_t ie_offset;      /* offset of IEs within the source bss_info */
    uint16_t ie_length;
    const uint8_t *ies;      /* points INTO the caller's buffer */
};

/*
 * Parses the FIRST bss_info record. Returns 1 and fills *Out on success;
 * SyncIdOut/BssCountOut may be NULL and are written only on success.
 *
 * Validation, all of it before any dereference, and a superset of what
 * brcmf_cfg80211_escan_handler does at cfg80211.c:3559-3597:
 *   - Length covers the 12-byte fixed header;
 *   - buflen is in [12, min(Length, BRCMF_ESCAN_BUF_SIZE)];
 *   - the record's own `length` covers the 128 fixed bytes this parser reads
 *     and fits inside buflen;
 *   - SSID_len <= 32;
 *   - ie_offset is inside [128, length] and ie_length <= length - ie_offset;
 *   - the chanspec yields a real frequency.
 * Anything else returns 0 and leaves *Out untouched.
 *
 * bss_count is NOT required to be 1 the way upstream requires it
 * (cfg80211.c:3577-3581). Upstream can afford that because it re-enters on
 * every event; refusing a legal multi-BSS event outright would silently drop
 * scan results here, so the count is reported and the iterator below is what
 * a caller uses to walk them.
 */
int AppleBcmWifiParseEscanResult(const uint8_t *Payload, size_t Length,
                                 uint32_t *SyncIdOut, uint16_t *BssCountOut,
                                 struct apple_bcm_wifi_bss *Out);

/*
 * Same, for the Index'th record, walking the vector by each record's own
 * `length` field exactly as cfg80211.c:3615-3620 does. Returns 1 on success,
 * 0 if Index is past the end or any record up to and including it fails the
 * validation above. Index 0 is equivalent to AppleBcmWifiParseEscanResult.
 */
int AppleBcmWifiParseEscanResultAt(const uint8_t *Payload, size_t Length,
                                   uint32_t Index,
                                   struct apple_bcm_wifi_bss *Out);

/*
 * ---------------------------------------------------------------------
 * D. Beacon synthesis.
 *
 * WDI wants a whole 802.11 management frame per BSS (WDI_BYTE_BLOB
 * BeaconFrame in WDI_TLV_BSS_ENTRY). Broadcom never gives us one: the escan
 * result carries the parsed fixed fields plus the IE blob, and the original
 * frame is gone. cfg80211 has the same input and solves it by taking the
 * fields separately (cfg80211_inform_bss_data at cfg80211.c:3290-3297), which
 * is not an option here -- so the frame is reconstructed from those fields.
 *
 * The reconstruction is faithful for everything a supplicant reads (BSSID,
 * capability, beacon interval, and every IE verbatim) and synthetic for
 * everything else: the timestamp is zero because the firmware does not report
 * the TSF in the escan path, the sequence number is zero, and the frame is
 * always typed as a Beacon even when the firmware learned the BSS from a
 * Probe Response. Nothing downstream of WDI can tell the difference from
 * these fields alone, and inventing a TSF would be worse than a zero.
 * ---------------------------------------------------------------------
 */

/* 24-byte 802.11 MAC header + 12-byte fixed beacon body. */
#define APPLE_BCM_WIFI_MAC_HEADER_BYTES 24u
#define APPLE_BCM_WIFI_BEACON_FIXED_BYTES 12u
#define APPLE_BCM_WIFI_BEACON_OVERHEAD_BYTES \
    (APPLE_BCM_WIFI_MAC_HEADER_BYTES + APPLE_BCM_WIFI_BEACON_FIXED_BYTES)

/* Frame Control for a Beacon: protocol version 0, type 0 (management),
 * subtype 8. Little-endian on the wire, so the first two bytes are 80 00. */
#define APPLE_BCM_WIFI_FC_BEACON 0x0080u

/*
 * Builds an 802.11 beacon frame: 24-byte MAC header (FC=0x0080 beacon,
 * duration 0, DA=broadcast, SA=BSSID, BSSID, seq 0), then the 12-byte fixed
 * body (timestamp 0, beacon interval, capability), then the IEs verbatim.
 * Returns bytes written, or 0 if it does not fit.
 */
size_t AppleBcmWifiBuildBeaconFrame(const struct apple_bcm_wifi_bss *Bss,
                                    uint8_t *Buffer, size_t BufferCapacity);

/*
 * ---------------------------------------------------------------------
 * E. Information elements.
 * ---------------------------------------------------------------------
 */

/* cfg80211.h:60-63, TLV_LEN_OFF / TLV_HDR_LEN / TLV_BODY_OFF / TLV_OUI_LEN. */
#define APPLE_BCM_WIFI_IE_HEADER_BYTES 2u

#define APPLE_BCM_WIFI_IE_ID_SSID 0u
#define APPLE_BCM_WIFI_IE_ID_RSN 48u
#define APPLE_BCM_WIFI_IE_ID_VENDOR 221u

/*
 * Finds an information element by id in an IE blob. Returns a pointer to the
 * element BODY and sets *BodyLength, or NULL. Must not read past End.
 *
 * Port of brcmf_parse_tlvs() (cfg80211.c:432-451), with one correction: that
 * walk advances by `len + TLV_HDR_LEN` AFTER only checking the length of the
 * element it matched, so a non-matching element with an over-long len walks
 * the pointer past the buffer and the `totlen >= TLV_HDR_LEN` guard is then
 * evaluated on an already-invalid position. Here the length is validated
 * before every step, matched or not.
 */
const uint8_t *AppleBcmWifiFindIe(const uint8_t *Ies, size_t IesLength,
                                  uint8_t ElementId, size_t *BodyLength);

/*
 * Security classification from the RSN/WPA IEs.
 *
 * RSN IE (id 48) body, IEEE 802.11-2020 9.4.2.24:
 *   +0  __le16 version (must be 1)
 *   +2  group cipher suite       (4 bytes: 3-byte OUI + selector)
 *   +6  __le16 pairwise count N, then N * 4 bytes
 *   ..  __le16 AKM count M, then M * 4 bytes
 *   ..  __le16 RSN capabilities  (optional)
 * AKM selectors under OUI 00-0F-AC: 2 = PSK, 6 = PSK-SHA256, 8 = SAE.
 *
 * WPA1 is the vendor IE (id 221) whose body starts with OUI 00-50-F2 and
 * type byte 1 -- the same shape brcmfmac looks for with
 * brcmf_parse_vndr_ies()/WPA_OUI (cfg80211.c and fwil_types.h's WPA_OUI
 * "\x00\x50\xF2"). A WPA1-only BSS reports UNKNOWN rather than WPA2_PSK: the
 * enum cannot express it and telling WDI "WPA2" would make it negotiate a
 * cipher suite the AP does not offer.
 *
 * Precedence: SAE beats PSK, because a WPA3 transition-mode AP advertises
 * both and the stronger one is the one worth attempting. RSN beats WPA1
 * beats the Privacy bit. Privacy with no RSN and no WPA is WEP. Neither is
 * OPEN. A malformed RSN IE is UNKNOWN, never OPEN -- misreporting an
 * encrypted BSS as open is the one error with a security consequence.
 */
enum apple_bcm_wifi_bss_security {
    APPLE_BCM_WIFI_BSS_SECURITY_OPEN = 0,
    APPLE_BCM_WIFI_BSS_SECURITY_WEP,
    APPLE_BCM_WIFI_BSS_SECURITY_WPA2_PSK,
    APPLE_BCM_WIFI_BSS_SECURITY_WPA3_SAE,
    APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN,
};

enum apple_bcm_wifi_bss_security AppleBcmWifiClassifyBssSecurity(
    const struct apple_bcm_wifi_bss *Bss);

#endif
