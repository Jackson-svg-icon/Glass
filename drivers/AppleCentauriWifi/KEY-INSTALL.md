# Key install, host authorization and re-key — implemented

Status: **builds for ARM64 (WDK 10.0.26100.6584), reviewed, not on hardware.**
Review changed three things: the key command's DMA slot is scrubbed, the
privacy-probe result survives associations, and an unanswered probe no longer
faults the session.

Command numbers and message layouts come from
`j813-linux/N1-NATIVE-DRIVER-SPEC-ADDENDUM-A.md`, which recovered them from
Apple's own command-number table (178 entries, anchor-verified:
`0x20000 -> AciConnect`, the opcode already proven on this hardware).

## What changed

| File | Change |
|---|---|
| `CentauriWifiWdi.h` | `CEN_WDI_KEY_DESC` gains `KeyPresent` and `Key[32]`. The old comment claimed nothing here could hold key material; it now says what actually happens. |
| `CentauriWifiWdi.cpp` | `KeyBlobFor()` mirrors `KeyDataLength()` so length and copy can never disagree. A 16-byte CCMP key is copied into the descriptor; every other cipher is left `KeyPresent = FALSE`. |
| `CentauriWifiRadio.c` | `WifiKeyInstall` sends `AciSetMasterKey` **0x30000**. `WifiHostAuthorize` sends `AciHostAuthorization` **0x10**. `WifiPrivacyProbe` sends read-only `AciGetPrivacyConfig` **0x31**, falling back to **0x70031**. `WifiPortOpen` now authorizes the host before opening. |
| `CentauriWifiCx.cpp` | `CxAddCipherKeys` installs each key, opens the port on the first success, scrubs the descriptor array, and no longer forces `STATUS_NOT_SUPPORTED`. |
| `CentauriWifi.h` | New prototypes, `HostAuthorized` latch, four new `WIFI_PORT_DIAG` fields, `WIFI_PORT_RECORD` 37 -> 41. |
| `AppleCentauriWifi.c` | Port record slots 37-40 documented and written. |

## Message bytes actually put on the wire

Frame (unchanged, and identical to `centauri_wifi.c:718-723`): length at `+0x10`,
sequence at `+0x12`, command at `+0x14`, payload at `+0x18`.

**`AciSetMasterKey` 0x30000** — payload 64 bytes, message 0x58:

```
payload+0x00  u32  ACI cipher, 4 = CCMP
payload+0x04  u16  key length, 16
payload+0x06  0
payload+0x0c  16   key bytes
```

Cipher and length are cross-checked against the firmware handler
(`KeyGen_FillKeyReqData` asserts on the length). Key offset and total message
size are read from Apple's send site at `0x1808ebb7c`. Everything else stays
zero, exactly as Apple leaves it.

**`AciHostAuthorization` 0x10** — message 25 bytes: 24-byte header plus one
payload byte, sent as 0 (Apple sends 0 at all four of its call sites).

**`AciGetPrivacyConfig` 0x31 / 0x70031** — no payload. Read-only; sent once at
device start.

## The one thing still guessed

Whether the firmware wants a pairwise-vs-group selector inside `AciSetMasterKey`
is **not proven**. Form A of Apple's message leaves those bytes zero, so the code
leaves them zero too rather than inventing a field. If key install is rejected,
this is the first suspect, and the group key and pairwise key are then
indistinguishable to the firmware.

What that means if the firmware keeps a single key for this form of the message:
whichever key Windows adds last replaces the other. Windows normally adds the
pairwise key and then the group key, so the firmware would end up encrypting
this station's unicast frames with the group key. The access point would drop
them (the link looks dead, DHCP does not complete), and until the link is torn
down any other station already on that network could read what this station
transmits and could forge frames to it, because every station there holds the
group key. That is accepted for the first boot on the owner's own network and
is the reason for the rule below; it is not acceptable as a shipping state.

Port rule that does not depend on the answer: the controlled port opens only
after this association's **pairwise** key has been installed. A group key
alone, or a group key that arrives first, never opens it. The driver cannot
see whether the firmware is actually encrypting; if the firmware were to accept
the commands and then pass data without a key, frames could leave in the clear,
and nothing on the host side can rule that out before the first boot. Check on
that boot that DHCP completes and a ping to the gateway works; if slot 40 is 2
and they do not, suspect the single-key case first.

If the first boot shows the single-key case, the next step is a selector field
(Form B of the message), not a workaround: a build that withholds the group key
would have to report an install that did not happen.

The first hardware boot answers the two open questions without any extra work:

- **`AppleCentauriWifiPortV1` slot 37** = which privacy opcode answered
  (`0x31` or `0x70031`, 0 = neither), slot 38 = its status. That settles the
  `0x70000` prefix question from the addendum. Both are written once per device
  start and are not reset by an association. A firmware that fetches the probe
  and never answers shows `STATUS_IO_TIMEOUT` (0xC00000B5) here and the start
  continues.
- **slot 39** = `AciHostAuthorization` status, **slot 40** = count of successful
  key installs for this association, **slot 26** = the result of the last
  key-add message as a whole (validation, `AciSetMasterKey`, then the port
  open and host authorization).
- A firmware that never answers `AciSetMasterKey` or `AciHostAuthorization` is
  a session fault (1.5 s command timeout): expect `AppleCentauriWifiFaultV1`
  and a firmware reload, with slot 26 = `STATUS_IO_TIMEOUT`.

So a single boot tells you whether keys reached firmware, whether the port
authorized, and which privacy namespace this firmware speaks — all from the port
record, no new instrumentation.

## Safety invariants preserved

- `KeyEverInstalled` is set **before** the first key byte is written, including
  when the command then fails: once a key byte is on the bus, this start never
  captures firmware memory again.
- Key bytes exist in three places inside the driver: the Cx descriptor array on
  the stack (scrubbed with `RtlSecureZeroMemory` after the loop), the radio's
  stack payload buffer (scrubbed immediately after `WifiCommand` returns), and
  the command slot in the DMA window that `WifiCommandStart` copies the message
  into (scrubbed once the firmware has fetched the command; after a timeout the
  slot is left to the device, as for every command). None is logged, recorded,
  or stored. The WDI request buffer is zeroed beyond its header before the
  request completes.
- Delete-key remains a counted no-op: the delete command number is not
  recovered, and a stale key that stops matching is harmless while a key deleted
  by guessing an opcode is not.
- No identifier contains `Passphrase`, `Pmk` or `StageKey` — verified by running
  the rig's own source checks: **F1 and E9 both pass**, with E9 now resolving
  `CEN_CMD_*` defines so a named opcode cannot slip past it.

## What was not done here

- **Not run on hardware.** The offline rig (`tests/e2e/centauri-native`) drives
  this code against a scripted firmware model; it cannot say what the real
  firmware does with these three commands.
- **EAPOL on TR24** assumes the TR25 descriptor and completion layout. A
  malformed TR24 completion stops CR192 draining (slot 18 keeps counting), the
  same rule Linux applies to TR25.
- **Re-key** uses the same command with the same index; the port is already Open
  so `WifiPortOpen` is skipped. That path is reasoned, not exercised.
- `AciPrivacyConfig` (write) is deliberately not called: its only observed send
  site passes an all-zero 40-byte message, so the field map is unknown and a
  write would be a guess. The read probe comes first.

## Next boot

1. Boot A/B as planned; stage the driver.
2. Bring up a network; watch `AppleCentauriWifiPortV1` slots 37-40.
3. If slot 40 > 0 and slot 39 = 0, the port is open: DHCP should complete.
4. If slot 40 = 0, read `KeyStatus` — `CipherOutOfPolicy` means
   `AciPrivacyConfig` must be sent before keys, anything else points at the
   pairwise/group selector.
