"""The Bluetooth function-reset policy contract.

This driver must NEVER issue a raw PCIe Initiate FLR on the BCM4388.

Measured on a live J414s, from EL2 through physical ECAM and completely
independently of Windows, at a mid-boot hold after the driver had written
Initiate FLR into fn1's PCI Express Device Control register:

    14e4:4434 [01:00.0] Wi-Fi      ident=0xffffffff   absent
    14e4:5f72 [01:00.1] Bluetooth  ident=0xffffffff   absent
    106b:100c [00:00.0] root port  command=0x407 status=0x16   healthy

m1n1 had logged "Port 0 link up (status 0xd9000001)" for the same boot before
Windows started. So the link trains and the bridge stays healthy, but the
endpoint stops answering configuration cycles once the FLR is issued -- and
both functions go together, because they are one die behind one link. Windows
reported CODE 45 on both radios; recovery needs a PERST cycle.

The supported alternative is to ask the PCI bus driver to perform the reset
through GUID_DEVICE_RESET_INTERFACE_STANDARD, which also leaves it owning the
configuration save/restore. When that interface is unavailable the driver must
simply continue WITHOUT a reset -- which is what hci_bcm4377.c does too, at
:2316-2320, where a failed pci_reset_function_locked() only produces a warning
and "trying to continue anyway".

These tests are structural on purpose. The regression they guard against is
somebody reinstating the hand-rolled fallback because "the reset is needed",
and no behavioural host test can catch that.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DRIVER = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.c"
CORE_C = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetoothCore.c"
CORE_H = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetoothCore.h"

FLR_BIT = "APPLE_BCM_BT_PCIE_INITIATE_FLR"


def strip_comments(text: str) -> str:
    """Remove C block and line comments so prose about the FLR does not count."""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


class AppleBcmBluetoothResetPolicyTests(unittest.TestCase):
    def test_driver_never_sets_the_initiate_flr_bit(self) -> None:
        code = strip_comments(DRIVER.read_text())
        for line in code.splitlines():
            if FLR_BIT not in line:
                continue
            self.fail(
                "AppleBcmBluetooth.c must not reference "
                f"{FLR_BIT} in code -- a raw FLR takes the whole BCM4388 off "
                f"the PCIe bus until PERST. Offending line: {line.strip()!r}"
            )

    def test_the_only_use_of_the_flr_bit_anywhere_is_masking_it_off(self) -> None:
        """Core.c may reference the bit, but only to clear it on restore.

        Restoring a saved Device Control dword is the one place the bit could
        be replayed by accident, so the sanitizer clears it. That is a `& ~`,
        never a `|`.
        """
        code = strip_comments(CORE_C.read_text())
        uses = [ln.strip() for ln in code.splitlines() if FLR_BIT in ln]
        self.assertTrue(uses, "the restore sanitizer must still mask the bit")
        for use in uses:
            flat = "".join(use.split())
            self.assertIn(
                f"~(uint32_t){FLR_BIT}",
                flat,
                f"{FLR_BIT} must only ever appear as a cleared mask: {use!r}",
            )
            self.assertNotRegex(
                flat,
                r"\|(\(uint32_t\))?" + FLR_BIT,
                f"{FLR_BIT} must never be OR-ed into a value: {use!r}",
            )

    def test_no_config_write_targets_the_pcie_device_control_register(self) -> None:
        """The FLR trigger lives at PcieCapOffset + 0x08; nothing may write it."""
        code = strip_comments(DRIVER.read_text())
        writes = re.findall(
            r"AppleBcmBtConfigWrite32\s*\(([^;]*?)\)\s*;", code, flags=re.DOTALL
        )
        for call in writes:
            flat = " ".join(call.split())
            self.assertNotIn(
                "APPLE_BCM_BT_PCIE_DEVICE_CONTROL",
                flat,
                "no configuration write may target the PCI Express Device "
                f"Control register: {flat!r}",
            )

    def test_reset_is_delegated_to_the_bus_driver(self) -> None:
        code = DRIVER.read_text()
        self.assertIn("GUID_DEVICE_RESET_INTERFACE_STANDARD", code)
        self.assertIn("AppleBcmBtGuidDeviceResetInterfaceStandard", code)
        self.assertIn("FunctionLevelDeviceReset", code)
        # The documented GUID, transcribed from wdmguid.h:168.
        self.assertRegex(
            code,
            r"0x649fdf26,\s*0x3bc0,\s*0x4813,\s*\{\s*0xad,\s*0x24,\s*0x7e,"
            r"\s*0x0c,\s*0x1e,\s*0xda,\s*0x3f,\s*0xa3\s*\}",
        )

    def test_missing_reset_interface_is_not_a_start_failure(self) -> None:
        """No reset must be a supported outcome, not an error path."""
        code = DRIVER.read_text()
        start = code.index("AppleBcmBtResetFunction(PAPPLE_BCM_BT_DEVICE_CONTEXT")
        end = code.index("AppleBcmBtEnsureMemoryDecodeEnabled(", start)
        body = code[start:end]
        self.assertIn("path=none", body)
        self.assertIn("Context->ResetSkipped = TRUE;", body)
        # The branch that reports path=none must return success, and must do
        # so before any other return -- i.e. the very next return statement
        # after the log has to be STATUS_SUCCESS.
        after_log = body[body.index("path=none"):]
        next_return = re.search(r"return\s+([A-Z_]+)\s*;", after_log)
        self.assertIsNotNone(next_return, "the no-reset branch must return")
        self.assertEqual(
            "STATUS_SUCCESS",
            next_return.group(1),
            "a missing reset interface must not fail the start",
        )

    def test_no_reset_is_requested_unless_a_devnode_opts_in(self) -> None:
        """Delegating the FLR to pci.sys does not make the FLR survivable.

        The measured wedge above is a property of the silicon, not of which
        driver wrote Initiate FLR: pci.sys performing the reset fixes the
        configuration save/restore (the first bug) and cannot fix the second.
        And the consequence is worse than a failed start -- pci.sys builds the
        fn1 devnode by reading fn1's configuration space, so a function that
        stops answering cannot be re-enumerated by a rescan, an
        uninstall/reinstall or a driver update. On 2026-08-01 the Bluetooth
        devnode survived one uninstall/rescan cycle and then vanished from the
        device tree entirely.

        So the request is opt-in per devnode and the default is no reset.
        """
        code = DRIVER.read_text()
        self.assertIn("AppleBcmBtFunctionResetAllowed", code)
        self.assertIn('L"AllowFunctionLevelReset"', code)

        gate = code.index("AppleBcmBtFunctionResetAllowed(WDFDEVICE Device)")
        gate_body = code[gate:code.index("\n}", gate)]
        # Absent or non-1 value must read as "not allowed": the default has to
        # be the safe one, so the query result is required, not assumed.
        self.assertIn("value == 1", gate_body)
        self.assertRegex(
            gate_body,
            r"NT_SUCCESS\(status\)\s*&&\s*value\s*==\s*1",
            "an unreadable or absent value must mean NO reset",
        )

        start = code.index("AppleBcmBtResetFunction(PAPPLE_BCM_BT_DEVICE_CONTEXT"
                           " Context)")
        end = code.index("AppleBcmBtEnsureMemoryDecodeEnabled(", start)
        body = code[start:end]
        gate_call = body.index("AppleBcmBtFunctionResetAllowed(")
        request = body.index("AppleBcmBtResetFunctionViaBusDriver(")
        self.assertLess(
            gate_call, request,
            "the opt-in gate must be consulted BEFORE the reset is requested",
        )

    def test_decode_gate_and_presence_check_survive(self) -> None:
        """Both guards must remain, on every path including the no-reset one."""
        code = DRIVER.read_text()
        self.assertIn("AppleBcmBtEnsureMemoryDecodeEnabled", code)
        self.assertIn("AppleBcmBtVerifyFunctionPresent", code)
        for where in ("pre-otp", "pre-firmware-boot",
                      "prepare-hardware-complete"):
            self.assertIn(f'"{where}"', code, f"missing gate call site {where}")

    def test_config_snapshot_machinery_is_retained(self) -> None:
        code = DRIVER.read_text()
        for symbol in (
            "AppleBcmBtSaveConfigSpace",
            "AppleBcmBtRestoreConfigSpace",
            "AppleBcmBtVerifyConfigIntact",
        ):
            self.assertIn(symbol, code, f"{symbol} must be retained")
        self.assertIn("APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS", CORE_H.read_text())


if __name__ == "__main__":
    unittest.main()
