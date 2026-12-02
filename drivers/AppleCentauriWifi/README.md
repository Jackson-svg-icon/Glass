# AppleCentauriWifi

J813/N1 Windows kernel driver: Alpha ACIPC, a WiFiCx extensible station over
the firmware's Ethernet-framed packet DMA, and NetAdapterCx packet queues.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation. The same build produces an ARM64
`CentauriWifiControl.exe` for administrator `status`, `scan` and `disconnect`.

Connecting belongs to Windows. The connect request sent to the firmware is
keyless (N1-NATIVE-DRIVER-SPEC.md section 3.2), so the firmware runs no
handshake; the association is reported to Windows as unauthorized and
Windows' own supplicant runs the WPA2 4-way handshake through an EAPOL-only
port gate (ethertype 0x888e, EAPOL transmitted on TR24). No control, structure
or field accepts network credentials. `WDI_SET_ADD_CIPHER_KEYS` is validated
and then installed: a 16-byte CCMP key becomes `AciSetMasterKey` (0x30000) to
the firmware, the pairwise key landing opens the port and sends
`AciHostAuthorization` (0x10) (a group key alone never opens it), and re-keys
use the same command. Key bytes live
only in two stack buffers and the command's DMA slot, each scrubbed with
`RtlSecureZeroMemory` when the command returns. Progress is
recorded in the device key as `AppleCentauriWifiConnectV2` and
`AppleCentauriWifiPortV1` (slot meanings in `AppleCentauriWifi.c`; slots 37-40
report the privacy probe, host authorization and key-install count). See
[KEY-INSTALL.md](KEY-INSTALL.md) for the exact bytes and the two behaviours still
unproven on hardware.

The scan backend has nonblocking begin/step/cancel operations and retains
bounded raw beacon/probe frames for the real WDK scan TLV encoder. The
`scan` control remains synchronous and rejects scans while connected. See
[the scan contract and replay](../../docs/j813-wifi-async-scan.md).
