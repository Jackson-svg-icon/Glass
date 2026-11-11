# Reversible embedded resource ownership

The unified resource preflight can fail before entering the J813 platform.
Successful RemoveEmbedded now releases that inventory claim after ordinary
cleanup, allowing a distinct device to claim the same normalized resources.

Claim states are free, inventory, platform-entered and removing. Start marks
platform-entered before calling the existing probe/session dispatcher. Removal
closes inventory admission first; each cleanup failure retains both claim and
storage for a removal retry. Only completed cleanup clears the exact pointer and
ranges before publishing free and destroying caller storage.

Platform-entered is deliberately retained even if the probe returns failure or
the owner service later stops. Removal returns DEVICE_BUSY before owner stop or
storage destruction. This is an explicit post-start cleanup limitation, not a
firmware retirement implementation. AgxwRemoveDevice must continue to propagate
RemoveEmbedded failures before freeing its adapter (the existing caller does).
No extra public API or shared device-layout change is needed.

## Verification

Run with the existing pinned project Python:

```
/Volumes/Untitled/aurora-silicon/m1n1/.venv/bin/python3 integration/j813-embedded-owner/run.py --out build/embedded-owner/e2e-new
/Volumes/Untitled/aurora-silicon/m1n1/.venv/bin/python3 integration/j813-unified-display/build.py --out build/embedded-owner/native-new
```

The actual-source workflow compiles the real resource validator, setter,
remove body and state helpers under ASan/UBSan. Its 59 checks cover release and
reclaim, all six modeled cleanup failure boundaries and successful retries,
foreign removal, Start-versus-remove admission and permanent post-entry refusal.
The pre-change baseline compiles and fails the release/reclaim assertion.
Windows cleanup services are modeled; no firmware, GPU or Windows qualification
is inferred. Native build compiles and links the complete ARM64 KMD and binds
400 observed compiler/source/header/library inputs.

The existing broader unified test extracts only the setter; when integrating,
its extraction must also include the new claim enum constants. This separate
workflow does not edit or replace that owner's in-progress test.

## Start/stop integration evidence

Mu 8c088cff already publishes opt-in AURA8171 with nine GPU and seven DCP
ranges, validates the six ADT memory carveouts and suppresses both legacy nodes.
No additional Mu field is justified by this lifecycle change.

The embedded platform dispatcher is not permanently closed: a valid one-shot
G/H/I session arm and successful OwnerStart set Handled=false, allowing the
existing OwnerActive branch to bypass the legacy G14 preparation and acquire
POST. Probe-only/unarmed/error paths remain closed. Failed POST acquisition is
not proof that the earlier DCP adoption was undone.

J813 OwnerStop keeps Run/DART/pages until reboot and skips inherited flip
restoration when an external surface is active. Generic
EnsureRetirementBarrierLocked returns success when the legacy takeover flag is
false; it therefore cannot prove J813 external-surface retirement. A later
graceful stop must replace external scanout with owned inherited backing,
observe its exact D590 completion while the owner still runs, then retire and
release external leases. This patch grants no such proof and no VSync claim.
