#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source and artifact guards for hardware-only AIC HAL fixes."""

import re
import struct
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "drivers/AicHal/HalExtAppleInterruptController.c"
TARGET_SOURCE = REPO / "drivers/AppleAic/aic_target.c"
BUILDER = REPO / "tools/internal/driver/build-aic2-halext-macos.sh"
HARDWARE_DLL = (
    REPO / "build/qemu-aic2/package/HalExtAppleInterruptController.dll"
)


def function_body(source: str, name: str, next_name: str) -> str:
    try:
        start = source.index(f"\n{name}(")
        end = source.index(f"\n{next_name}(", start)
    except ValueError:
        raise AssertionError(f"cannot isolate {name}")
    return source[start:end]


class AicHalHardwareContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.target_source = TARGET_SOURCE.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")
        cls.local_unit = function_body(
            cls.source,
            "AppleAicInitializeLocalUnit",
            "AppleAicDelayedGicInitializeLocalUnit",
        )
        cls.ring_ipi = function_body(
            cls.source, "NtasiRingFastIpi", "NtasiQueueFastIpi"
        )
        cls.queue_ipi = function_body(
            cls.source, "NtasiQueueFastIpi", "NtasiPopPendingIpiClass"
        )
        cls.capture_carrier = function_body(
            cls.source,
            "NtasiCaptureCarrierLineState",
            "AppleAicCarrierSetLineState",
        )
        accept_start = cls.source.index("\nAppleAicAcceptAndGetSource(")
        eoi_start = cls.source.index(
            "\nstatic VOID AppleAicEndOfInterrupt(", accept_start
        )
        set_line_start = cls.source.index("\nAppleAicSetLineState(", eoi_start)
        cls.accept = cls.source[accept_start:eoi_start]
        cls.eoi = cls.source[eoi_start:set_line_start]

    def test_local_unit_id_is_compact_mpidr_not_logical_index(self):
        self.assertIn("Mpidr = _ReadStatusReg", self.local_unit)
        self.assertIn(
            "*LocalUnitId = ntasi_aic_compact_mpidr(Mpidr)",
            self.local_unit,
        )
        self.assertIn("mpidr & UINT64_C(0x00ffffff)", self.target_source)
        self.assertIn("(mpidr >> 8) & UINT64_C(0xff000000)", self.target_source)
        self.assertNotIn("*LocalUnitId = ProcessorNumber", self.local_unit)

    def test_hardware_build_is_the_default(self):
        self.assertIn(
            "enable_qemu_mmio_tracing=${NTASI_ENABLE_QEMU_MMIO_TRACING:-0}",
            self.builder,
        )
        self.assertIn(
            "enable_qemu_ipi_doorbell=${NTASI_ENABLE_QEMU_IPI_DOORBELL:-$enable_qemu_mmio_tracing}",
            self.builder,
        )
        self.assertIn(
            "-DNTASI_ENABLE_QEMU_IPI_DOORBELL=$enable_qemu_ipi_doorbell",
            self.builder,
        )

    def test_real_fast_ipi_is_not_controlled_by_trace_output(self):
        self.assertIn("if (NTASI_ENABLE_QEMU_IPI_DOORBELL)", self.ring_ipi)
        self.assertNotIn("NTASI_ENABLE_QEMU_MMIO_TRACING", self.ring_ipi)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 0, 0)", self.ring_ipi)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 0, 1)", self.ring_ipi)

    def test_every_published_ipi_class_rings_a_wake_edge(self):
        publish = self.queue_ipi.index("InterlockedOr")
        ring = self.queue_ipi.index("NtasiRingFastIpi", publish)
        self.assertLess(publish, ring)
        self.assertNotRegex(
            self.queue_ipi,
            re.compile(r"if\s*\(\s*Previous\s*!=\s*0\s*\)"),
        )
        self.assertIn("(Previous & Bit) == 0", self.queue_ipi)

    def test_aliased_carrier_lines_do_not_use_aic1_priority_gating_on_aic2(self):
        self.assertGreaterEqual(
            self.capture_carrier.count(
                "!NtasiLineAdmissionIsPriorityGated(Context)"
            ),
            2,
        )
        self.assertIn(
            "Priority > (ULONG)Context->CurrentPriority[TargetCpu]",
            self.capture_carrier,
        )

    def test_fast_ipi_is_active_until_controller_eoi(self):
        retry = self.accept.index("raw_event == Raw")
        local_pop = self.accept.index("NtasiPopPendingLocalRequest", retry)
        pop = self.accept.index("NtasiPopPendingIpiClass", local_pop)
        begin = self.accept.index("ntasi_aic_native_begin_ipi_event", pop)
        self.assertLess(retry, local_pop)
        self.assertLess(local_pop, pop)
        self.assertLess(pop, begin)
        self.assertIn("NTASI_AIC_EVENT_TYPE_IPI", self.eoi)
        self.assertIn("*Active = (struct ntasi_aic_native_active_event){0}", self.eoi)
        self.assertIn("NtasiCommitFastIpiTransport", self.eoi)
        self.assertIn("Context->PendingIpiMask[Cpu] != 0", self.eoi)
        self.assertIn("Context->PendingLocalRequestMask[Cpu] != 0", self.eoi)

    def test_nested_interrupts_use_a_per_cpu_lifo_token_stack(self):
        header = (
            REPO
            / "drivers/AicHal/HalExtAppleInterruptController.h"
        ).read_text(encoding="utf-8")
        self.assertIn("NTASI_AIC_MAX_ACTIVE_DEPTH 16u", header)
        self.assertIn(
            "Active[NTASI_AIC_MAX_CPUS][NTASI_AIC_MAX_ACTIVE_DEPTH]",
            header,
        )
        self.assertIn("ActiveDepth[NTASI_AIC_MAX_CPUS]", header)
        self.assertIn("Active = &Context->Active[Cpu][Depth]", self.accept)
        self.assertIn("Context->ActiveDepth[Cpu] = Depth + 1", self.accept)
        self.assertIn("Active = &Context->Active[Cpu][Depth - 1]", self.eoi)
        self.assertIn("Context->ActiveDepth[Cpu] = Depth - 1", self.eoi)

    def test_classless_redundant_ipi_transport_is_retired(self):
        carrier = self.accept.index("Result.ipi_carrier")
        carrier_class = self.accept.index("IpiClass = 0", carrier)
        no_class = self.accept.index("!NtasiPopPendingIpiClass")
        commit = self.accept.index("NtasiCommitFastIpiTransport", no_class)
        spurious = self.accept.index("return InterruptBeginSpurious", commit)
        self.assertLess(carrier, carrier_class)
        self.assertLess(carrier_class, no_class)
        self.assertLess(no_class, commit)
        self.assertLess(commit, spurious)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 1, 1)", self.source)
        self.assertIn("NTASI_AIC_IPI_PENDING", self.source)

    def test_built_default_artifact_contains_fast_ipi_msrs(self):
        if not HARDWARE_DLL.exists():
            self.skipTest("default HAL artifact is absent")
        data = HARDWARE_DLL.read_bytes()
        words = struct.unpack(
            f"<{len(data) // 4}I", data[: len(data) // 4 * 4]
        )
        for opcode in (0xD51DF000, 0xD51DF020, 0xD51DF120):
            with self.subTest(opcode=hex(opcode)):
                self.assertGreater(
                    sum((word & ~0x1F) == opcode for word in words), 0
                )


if __name__ == "__main__":
    unittest.main()
