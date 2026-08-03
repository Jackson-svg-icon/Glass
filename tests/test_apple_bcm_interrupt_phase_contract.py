"""The interrupt-dependent bring-up phase contract.

KMDF connects a device's interrupts AFTER EvtDevicePrepareHardware and AFTER
EvtDeviceD0Entry, immediately before EvtDeviceD0EntryPostInterruptsEnabled:

    EvtDevicePrepareHardware
    EvtDeviceD0Entry
    <framework calls IoConnectInterruptEx for every WDFINTERRUPT>
    EvtInterruptEnable
    EvtDeviceD0EntryPostInterruptsEnabled

Both radios used to do their entire bring-up -- firmware boot, doorbells,
mailbox unmask, and every command that waits for an answer -- inside
EvtDevicePrepareHardware. With the interrupt provably not connected in that
window, those waits could ONLY ever complete by polling. That made every
"no MSI delivery within N ms; falling back to polling" line structural rather
than measured, and it meant a message-signaled interrupt could not have been
observed on this platform even if every other part of the stack were perfect.

These tests pin the split so it cannot silently regress. They are deliberately
structural (which function contains which call) rather than behavioural,
because the failure they guard against is a refactor that moves one wait back
across the boundary -- which no host test of behaviour would catch.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WIFI_C = ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c"
BT_C = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.c"
WIFI_H = ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.h"
BT_H = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.h"
COMMON = ROOT / "drivers" / "AppleBcmCommon"
WIFI_BUILD = ROOT / "tools" / "internal" / "driver" / "build-apple-bcm-wifi-macos.sh"
BT_BUILD = ROOT / "tools" / "internal" / "driver" / "build-apple-bcm-bluetooth-macos.sh"


def function_body(source: str, name: str) -> str:
    """Return the brace-balanced body of the definition of `name`.

    Matches the definition, not a call or a forward declaration: the opening
    brace must follow the parameter list directly.
    """
    pattern = re.compile(r"\b" + re.escape(name) + r"\s*\(")
    for match in pattern.finditer(source):
        cursor = source.find("(", match.end() - 1)
        depth = 0
        for index in range(cursor, len(source)):
            if source[index] == "(":
                depth += 1
            elif source[index] == ")":
                depth -= 1
                if depth == 0:
                    cursor = index + 1
                    break
        tail = source[cursor:cursor + 200].lstrip()
        if not tail.startswith("{"):
            continue  # a declaration, not a definition
        start = source.index("{", cursor)
        depth = 0
        for index in range(start, len(source)):
            if source[index] == "{":
                depth += 1
            elif source[index] == "}":
                depth -= 1
                if depth == 0:
                    return source[start:index + 1]
    raise AssertionError(f"no definition of {name} found")


class CallbackRegistrationTests(unittest.TestCase):
    def test_both_radios_register_the_post_interrupts_callback(self):
        for path, callback in (
            (WIFI_C, "AppleBcmWifiEvtD0EntryPostInterruptsEnabled"),
            (BT_C, "AppleBcmBtEvtD0EntryPostInterruptsEnabled"),
        ):
            source = path.read_text()
            self.assertIn(
                "callbacks.EvtDeviceD0EntryPostInterruptsEnabled =",
                source,
                f"{path.name} must register a post-interrupts-enabled callback; "
                "without it there is no point in the driver's lifetime at which "
                "an interrupt is known to be connected",
            )
            self.assertIn(callback, source)

    def test_both_headers_declare_it_with_the_wdf_role_type(self):
        for path in (WIFI_H, BT_H):
            self.assertIn(
                "EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED",
                path.read_text(),
                f"{path.name} must declare the callback with its WDF role type "
                "so the signature cannot drift from what the framework calls",
            )


class WifiPhaseSplitTests(unittest.TestCase):
    def setUp(self):
        source = WIFI_C.read_text()
        self.prepare = function_body(source, "AppleBcmWifiEvtPrepareHardwarePhysical")
        self.phase2 = function_body(source, "AppleBcmWifiStartInterruptDependentPhase")

    def test_prepare_hardware_never_starts_the_datapath(self):
        """Posting buffers, unmasking the mailbox and ringing host-ready are
        the moment the device may first signal. All three live in
        AppleBcmWifiHwStartDatapath and must not run before the connect."""
        self.assertNotIn("AppleBcmWifiHwStartDatapath", self.prepare)
        self.assertIn("AppleBcmWifiHwStartDatapath", self.phase2)

    def test_prepare_hardware_never_waits_for_a_firmware_answer(self):
        for call in ("AppleBcmWifiHwQueryFirmwareVersion", "APPLE_BCM_WIFI_C_UP"):
            self.assertNotIn(
                call,
                self.prepare,
                f"{call} waits on a firmware completion and must run with the "
                "interrupt connected, or the wait is a poll by construction",
            )
            self.assertIn(call, self.phase2)

    def test_ring_construction_stays_in_prepare_hardware(self):
        """The split is at the first device-visible action, not earlier.
        Allocating and describing rings touches no doorbell, so keeping it in
        PrepareHardware keeps resource failures attributable to resources."""
        self.assertIn("AppleBcmWifiHwInitRings", self.prepare)
        self.assertNotIn("AppleBcmWifiHwInitRings", self.phase2)

    def test_prepare_hardware_does_not_claim_completion(self):
        source = WIFI_C.read_text()
        wrapper = function_body(source, "AppleBcmWifiEvtPrepareHardware")
        self.assertIn(
            "context->SyntheticDevice",
            wrapper,
            "the physical path is only half done when PrepareHardware returns, "
            "so STAGE_COMPLETE may only be claimed for the synthetic transport",
        )

    def test_release_hardware_returns_the_dart_client(self):
        source = WIFI_C.read_text()
        release = function_body(source, "AppleBcmWifiEvtReleaseHardware")
        self.assertIn(
            "AppleBcmWifiReleaseDartClient",
            release,
            "leaving SID-1 mappings behind would strand PTEs for a device that "
            "is no longer driven, and the next start would then reject the "
            "carveout as a corrupt handoff",
        )
        self.assertIn("AppleBcmWifiHwStop", release)


class BluetoothPhaseSplitTests(unittest.TestCase):
    def setUp(self):
        source = BT_C.read_text()
        self.prepare = function_body(source, "AppleBcmBtPrepareHardwarePhysical")
        self.phase2 = function_body(source, "AppleBcmBtStartInterruptDependentPhase")

    def test_prepare_hardware_never_boots_the_controller(self):
        for call in (
            "AppleBcmBtBootFirmware",
            "AppleBcmBtSetupRti",
            "AppleBcmBtSetupHciRings",
            "AppleBcmBtRunHciInit",
        ):
            self.assertNotIn(
                call,
                self.prepare,
                f"{call} waits on the controller and must run with the "
                "interrupt connected",
            )
            self.assertIn(call, self.phase2)

    def test_dart_client_is_acquired_before_the_split(self):
        """Acquiring the DART client waits on a sibling driver, not on the
        controller, so it belongs in PrepareHardware where its failure is
        attributable to the provider rather than to the radio."""
        self.assertIn("AppleBcmDartClientAcquire", self.prepare)
        self.assertNotIn("AppleBcmDartClientAcquire", self.phase2)

    def test_prepare_hardware_does_not_claim_a_connected_message(self):
        self.assertNotIn(
            "one MSI message connected",
            BT_C.read_text(),
            "PrepareHardware cannot know that a message interrupt was "
            "connected: the framework has not connected anything yet, and "
            "IoConnectInterruptEx may still fall back to a line interrupt "
            "behind KMDF's FallBackServiceRoutine",
        )

    def test_the_physical_path_publishes_its_hci_child(self):
        """A healthy transport with no child PDO is indistinguishable from a
        missing radio: nothing binds MS_BTHX_BTHMINI and bthport never sees a
        controller. The synthetic path always published one; the physical path
        did not, so a fully working controller would still have looked like
        'Windows has no Bluetooth'."""
        self.assertIn("AppleBcmBtCreateChild", self.phase2)

    def test_line_based_connect_is_refused_a_second_time(self):
        self.assertIn(
            "ConnectedMessageSignaled",
            self.phase2,
            "a resource-level check cannot catch a silent IoConnectInterruptEx "
            "fallback; the connected state must be checked independently",
        )


class GateInstrumentationTests(unittest.TestCase):
    def test_gates_one_and_two_run_in_prepare_hardware(self):
        for path, name in (
            (WIFI_C, "AppleBcmWifiEvtPrepareHardwarePhysical"),
            (BT_C, "AppleBcmBtPrepareHardwarePhysical"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("AppleBcmInterruptDiagReadPolicy", body)
            self.assertIn("AppleBcmInterruptDiagDescribeResources", body)

    def test_gates_three_and_four_run_after_the_connect(self):
        for path, name in (
            (WIFI_C, "AppleBcmWifiStartInterruptDependentPhase"),
            (BT_C, "AppleBcmBtStartInterruptDependentPhase"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("AppleBcmInterruptDiagDescribeConnected", body)
            self.assertIn("AppleBcmInterruptDiagReportMsi", body)

    def test_the_msi_address_expectation_is_live_not_compiled_in(self):
        """The address pci.sys programmed is compared against the doorbell IOVA
        the DART provider reported for THIS boot. Comparing against a constant
        would pass even if the provider and the HAL disagreed, which is the
        exact drift that makes every message fault in the DART."""
        for path, name in (
            (WIFI_C, "AppleBcmWifiStartInterruptDependentPhase"),
            (BT_C, "AppleBcmBtStartInterruptDependentPhase"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("MsiDoorbellIova", body)

    def test_each_driver_summarizes_the_gate_ladder_once(self):
        for path in (WIFI_C, BT_C):
            source = path.read_text()
            self.assertEqual(
                source.count("AppleBcmInterruptDiagSummarize"),
                1,
                f"{path.name} must emit exactly one MSI-GATES verdict per start",
            )


class SharedSourceTests(unittest.TestCase):
    def test_the_diagnostics_core_is_portable(self):
        """AppleBcmMsiDiag.c must stay host-testable: no kernel headers."""
        source = (COMMON / "AppleBcmMsiDiag.c").read_text()
        for forbidden in ("<ntddk.h>", "<wdf.h>", "<wdm.h>"):
            self.assertNotIn(forbidden, source)

    def test_both_builds_compile_the_shared_diagnostics(self):
        for path in (WIFI_BUILD, BT_BUILD):
            script = path.read_text()
            for source in ("AppleBcmMsiDiag.c", "AppleBcmInterruptDiag.c"):
                self.assertIn(
                    source,
                    script,
                    f"{path.name} must compile {source} or the driver will not "
                    "link",
                )

    def test_the_mirrored_line_base_is_guarded_by_a_static_assert(self):
        test_source = (COMMON / "tests" / "AppleBcmMsiDiagTests.c").read_text()
        self.assertIn("NTASI_AIC2_T6020_MSI_ADDRESS == NTASI_DART_MSI_DOORBELL_IOVA",
                      test_source)
        self.assertIn(
            "NTASI_APPLE_BCM_MSI_AIC_LINE_BASE == NTASI_AIC2_T6020_MSI_FIRST",
            test_source,
        )


class VersionTests(unittest.TestCase):
    def test_both_radios_moved_off_the_version_that_never_ran(self):
        """0.4.0.0 is the signed build whose bring-up ran entirely before the
        interrupt was connected. The behaviour change is large enough that the
        two must be distinguishable in a deploy log.

        Asserts "strictly newer than 0.4.0.0", NOT a literal version.

        This used to pin the string "0.5.0.0". That fought the one thing this
        INF value exists to do: `dism /Add-Driver` will NOT replace a package
        in the driver store whose DriverVer is unchanged, so a bump is
        MANDATORY whenever the INF's content changes. MEASURED 2026-07-31:
        AppleBcmWifi's INF gained a ManifestPath AddReg, was deployed twice
        with DriverVer still 07/30/2026,0.5.0.0, and Windows kept serving the
        OLD package -- the devnode never got ManifestPath and stayed at
        0xC0000182 through an uninstall + rescan. A literal pin here would
        have made the necessary fix look like a test regression.
        """
        floor = (0, 4, 0, 0)
        for path in (
            ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.inx",
            ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.inx",
        ):
            line = next(
                text for text in path.read_text().splitlines()
                if text.startswith("DriverVer")
            )
            version = tuple(int(part) for part in line.split(",")[1].split("."))
            self.assertGreater(
                version, floor, f"{path.name}: {line} is not newer than 0.4.0.0"
            )


if __name__ == "__main__":
    unittest.main()
