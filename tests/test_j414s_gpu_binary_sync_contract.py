import pathlib
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
IOCTL_SYNC = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" / "ioctl_sync.c"
)


class J414sGpuBinarySyncContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = IOCTL_SYNC.read_text(encoding="utf-8")

    def function_body(self, name: str, next_name: str) -> str:
        start = self.source.index(name)
        end = self.source.index(next_name, start)
        return self.source[start:end]

    def test_signal_reset_array_preflights_before_any_mutation(self):
        body = self.function_body(
            "AgxkmdSyncobjArrayApply(",
            "AgxkmdIoctlSyncobjSignal(",
        )

        sync_lock = body.index("WdfSpinLockAcquire(Dev->SyncLock)")
        async_lock = body.index("WdfSpinLockAcquire(Dev->AsyncLock)")
        preflight = body.index("agxkmd_async_binary_mutation_preflight(")
        mutation_loop = body.index(
            "for (i = 0; i < args->count_handles; i++) {", preflight + 1
        )
        signal = body.index("agxkmd_async_binary_signal_replace(")
        reset = body.index("ntasi_kmd_syncobj_reset(")

        self.assertLess(sync_lock, async_lock)
        self.assertLess(async_lock, preflight)
        self.assertLess(preflight, mutation_loop)
        self.assertLess(mutation_loop, signal)
        self.assertLess(mutation_loop, reset)
        self.assertIn("AGXKMD_ASYNC_ERR_BUSY", self.source)
        self.assertNotIn("int (*Op)", body)

    def test_direct_signal_replaces_then_refreshes_only_remaining_edges(self):
        body = self.function_body(
            "AgxkmdSyncobjArrayApply(",
            "AgxkmdIoctlSyncobjSignal(",
        )

        replace = body.index("agxkmd_async_binary_signal_replace(")
        refresh = body.index("agxkmd_async_refresh(")
        kick = body.index("AgxkmdAsyncSubmissionKick(Dev)")

        self.assertLess(replace, refresh)
        self.assertLess(refresh, kick)
        self.assertIn("if (NT_SUCCESS(status) && !Reset)", body)

    def test_binary_transfer_destination_is_gated_and_detached(self):
        body = self.function_body(
            "AgxkmdIoctlSyncobjTransfer(",
            "AgxkmdSyncobjWaitEvaluate(",
        )

        sync_lock = body.index("WdfSpinLockAcquire(Dev->SyncLock)")
        async_lock = body.index("WdfSpinLockAcquire(Dev->AsyncLock)")
        classify = body.index("args->dst_point == 0")
        preflight = body.index("agxkmd_async_binary_mutation_preflight(")
        transfer = body.index("ntasi_kmd_syncobj_transfer(")
        forget = body.index("agxkmd_async_forget_handle(")
        refresh = body.index("agxkmd_async_refresh(")

        self.assertLess(sync_lock, async_lock)
        self.assertLess(async_lock, classify)
        self.assertLess(classify, preflight)
        self.assertLess(preflight, transfer)
        self.assertLess(transfer, forget)
        self.assertLess(forget, refresh)
        self.assertIn(
            "kind !=\n            NTASI_KMD_SYNCOBJ_TIMELINE", body
        )


if __name__ == "__main__":
    unittest.main()
