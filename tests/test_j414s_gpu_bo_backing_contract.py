import pathlib
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
DRIVER = REPO / "drivers" / "AppleAgxGpu"
IOCTL_GEM = DRIVER / "src" / "driver" / "ioctl_gem.c"
BUILD = DRIVER / "build-macos.sh"
PROJECT = DRIVER / "AppleAgxGpu.vcxproj"
CORE = DRIVER / "cores" / "agx-bo-backing-core"


def function_body(source: str, name: str) -> str:
    start = source.index(name)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise AssertionError(f"unterminated function {name}")


class J414sGpuBoBackingContractTests(unittest.TestCase):
    def test_gem_create_requests_exact_16k_chunks(self) -> None:
        source = IOCTL_GEM.read_text(encoding="utf-8")
        create = function_body(source, "AgxkmdIoctlGemCreate")

        self.assertIn(
            "skipBytes.QuadPart = NTASI_AGX_UAT_PAGE_SIZE", create
        )
        self.assertIn("MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS", create)
        self.assertIn("MM_ALLOCATE_FULLY_REQUIRED", create)
        self.assertNotIn("MM_ALLOCATE_PREFER_CONTIGUOUS", create)
        self.assertIn("MmGetMdlByteCount(mdl) != allocationSize", create)
        self.assertIn("ntasi_agx_bo_pfns_to_uat_pages", create)

    def test_gem_cache_policy_preserves_asahi_writeback_flag(self) -> None:
        source = IOCTL_GEM.read_text(encoding="utf-8")
        create = function_body(source, "AgxkmdIoctlGemCreate")
        mmap = function_body(source, "AgxkmdIoctlGemMmap(")

        self.assertIn("NTASI_KMD_UAPI_GEM_WRITEBACK", create)
        self.assertIn("? MmCached", create)
        self.assertIn(": MmWriteCombined", create)
        self.assertIn("allocationSize, cacheType", create)
        self.assertIn(".CacheType = cacheType", create)
        self.assertIn("backing->CacheType", mmap)
        self.assertNotIn("UserMode, MmCached", mmap)

    def test_failure_and_close_preserve_mdl_ownership(self) -> None:
        source = IOCTL_GEM.read_text(encoding="utf-8")
        create = function_body(source, "AgxkmdIoctlGemCreate")
        release = function_body(source, "AgxkmdBoReleaseBackingLocked")

        self.assertGreaterEqual(create.count("MmFreePagesFromMdl(mdl)"), 3)
        self.assertGreaterEqual(create.count("ExFreePool(mdl)"), 3)
        self.assertIn("MmFreePagesFromMdl(backing->Mdl)", release)
        self.assertIn("ExFreePool(backing->Mdl)", release)
        self.assertNotIn("MmFreeContiguousMemory", source)

    def test_portable_backing_validator_is_linked_everywhere(self) -> None:
        ioctl_gem = IOCTL_GEM.read_text(encoding="utf-8")
        build = BUILD.read_text(encoding="utf-8")
        project = PROJECT.read_text(encoding="utf-8")

        self.assertTrue((CORE / "agx_bo_backing.c").is_file())
        self.assertTrue((CORE / "test_agx_bo_backing.c").is_file())
        self.assertIn("agx-bo-backing-core/agx_bo_backing.h", ioctl_gem)
        self.assertIn("agx-bo-backing-core/agx_bo_backing.c", build)
        self.assertIn(
            r"cores\agx-bo-backing-core\agx_bo_backing.c", project
        )


if __name__ == "__main__":
    unittest.main()
