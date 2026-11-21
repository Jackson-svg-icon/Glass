# Failure modes of the off-screen test program (written before the code)

The program: tools/one-tree/offscreen-test, built by build.sh (called by
tools/one-tree/build-package.py) into the package as aurora-offscreen-test.exe;
a small form of the boot 140/153 probe (integration/j813-native-triton/probe.c),
graphics only. Run from the guest agent's own session through wtrun.exe
(CreateProcessW, own token, default desktop), never in the user's session; it
shows nothing on screen. One run: find the combined adapter, create a D3D11
device on it, draw a known pattern into an off-screen 64x64 target, copy it to
a staging texture, read it back, compare every pixel, write the result file,
end the process. Coordinator's requirements: RULINGS-20261121.md, "Step 3".

The stack under test: Direct3D runtime (System32 d3d11.dll) -> our DLL
AuroraD3D11Triton.dll (admits this process only through the driver-key value
AgxwFirstDrawTest = 0x4631334A and the image base name AGXW_AGREE_TEST_IMAGE,
"aurora-offscreen-test.exe"; agxw_agreement.h section 5) -> DXVK -> vulkan-1.dll
-> Mesa vulkan_asahi.dll -> AppleAgxWddm.sys. With the kernel's lift switch
(AgxwJ813FirstDrawLift) off the first GPU submit is refused; that must end as a
clean, reported `submit-refused`, not a crash or a hang.

## Outcomes

Each outcome has ONE exit code and ONE first word of the result file.

| code | word | meaning |
|---|---|---|
| 0 | `pass` | every one of the 4096 pixels equals the expected pattern |
| 10 | `no-device` | no adapter of ours, or D3D11CreateDevice failed (the DLL's gate refused, the backend failed), or the device is not on the chosen adapter / not served by our DLL from the path the kernel named |
| 20 | `submit-refused` | the device exists, and the device was removed, hung or reset at a call after it (flush or map included), or the read-back Map failed, or no completion arrived within the wait limit while the device was alive (`cause=no-completion`, "submit-refused (no completion)") |
| 30 | `readback-differs` | Map succeeded, the device is alive, and at least one pixel differs (or the mapping has no data / an impossible row pitch); the file gives the count, the first differing pixel, its value and the expected value |
| 40 | `timeout` | the program's own watchdog fired (default 60 s, `--timeout-ms` 1000..600000): a phase hung that is not the program's own polled GPU wait; the file names the phase |
| 50 | `setup-error` | anything that is ours to fix before or around the device: bad arguments, the result file cannot be prepared, a refused environment variable, a wrong image name, a System32 DLL that does not load from its path, a shader that does not compile, a device call that fails while the device is alive |
| 60 | `crash` | an unhandled exception (or abort) in any thread; the file gives the exception code and address |

The result file: `--out <file>` (mandatory). First line exactly
`<word> code=<n> phase=<phase>`, then `key=value` detail lines in a fixed order
(cause, call and HRESULT, removed reason, adapter LUID, DLL path, pixel compare,
exception, wait time, timeout and elapsed time, version marker, message). ASCII
or UTF-8, no BOM, every line ends with LF. A missing file means the process was
killed from outside or fast-failed; the sheet reads that as `crash`.

Phases, in order: `args`, `output`, `image-name`, `environment`, `load`,
`compile`, `adapter`, `create-device`, `identity`, `resources`, `draw`, `flush`,
`wait`, `compare`, `result`.

## Ways it could fail to keep that promise

Check column: `host` = a check in otest_core_tests.c (the portable core, run
natively by run-host-tests.sh, also under ASan/UBSan: the dry run); `source` =
a check by run-host-tests.sh on the text of main.c / otest_core.c; `build` = a
check in build.sh on the built image; `machine` = only a run on J813 shows it.

1. A hang inside the driver (a wait that never returns) keeps the process alive
   past the sheet's patience. Guard: a watchdog thread, started right after the
   arguments are parsed and before any DLL is loaded, writes `timeout` with the
   phase and ends its own process with TerminateProcess (never ExitProcess,
   which runs DLL detach code and can deadlock on the loader lock).
   Check: host (watchdog that wins the claim writes `timeout` code 40; phase
   names); source (CreateThread of the watchdog comes before the first
   LoadLibraryExW; TerminateProcess present; ExitProcess absent).
2. The timeout bounds are not what the sheet was told. Guard: default 60000 ms;
   `--timeout-ms` only decimal digits, no sign, no leading zero, 1000..600000.
   Check: host.
3. The result file is half-written when the watchdog fires during a normal
   write, or two writers both write. Guard: every result goes to `<file>.tmp`
   and is renamed into place (MoveFileExW REPLACE_EXISTING | WRITE_THROUGH);
   one interlocked "result claimed" flag: the first of main path, watchdog and
   crash handler to take it is the only writer; the others park.
   Check: host (exactly one of many racing threads wins; a second claim by any
   owner fails); source (MoveFileExW with MOVEFILE_REPLACE_EXISTING, `.tmp`).
4. The claimant hangs or crashes while writing, so nobody ends the process.
   Guard: the watchdog never parks: when it loses the claim it waits for the
   claimant's "written" flag, then ends the process with the claimant's code;
   if the flag is not set within a grace of 3000 ms it writes its own `timeout`
   (phase as reached, message naming the stuck owner) through `<file>.wd.tmp`
   and ends the process with 40.
   Check: host (the watchdog's decision for: won; lost and written; lost, not
   written, inside the grace; lost, not written, past the grace).
5. A stale result from an earlier run is read as this run's. Guard: at start
   (phase `output`) the program deletes `<file>` and `<file>.tmp`, then creates
   and removes `<file>.tmp` once to prove the folder is writable; failure is 50
   with the reason on stderr. Check: source (DeleteFileW of the final path).
6. A crash (access violation in a driver DLL, on any thread) ends the process
   with no file. Guard: an unhandled-exception filter (installed first, and again
   after the device is made, in case a DLL replaced it) and a SIGABRT handler
   write `crash` with the exception code and address and end the process with
   60. The writer allocates nothing: static buffers, the core's own formatting
   (no printf family, no heap). Residual: a fast-fail, a stack overflow with no
   stack left, or an outside kill leaves no file (the sheet reads `crash`).
   Check: host (crash text: code 60, exception and address lines); source
   (SetUnhandledExceptionFilter twice, signal(SIGABRT); otest_core.c calls no
   malloc and no printf family).
7. A device-removed status is reported as `readback-differs` because Map's
   success or failure is not cross-checked. Guard: GetDeviceRemovedReason after
   every failing device call and after a successful Map; removed beats differs:
   a successful Map on a removed device is `submit-refused`; the pixels are
   compared only for a successful Map on a live device. Check: host (the poll
   classification: removed reason failed + Map S_OK = lost; Map S_OK + alive =
   done); source (in the device section every `FAILED(hr)` goes to the one
   helper that calls GetDeviceRemovedReason).
8. A refused submit shows up only as a wait that never ends (the fence is never
   signalled). Guard: the read-back is Map with D3D11_MAP_FLAG_DO_NOT_WAIT,
   polled; the wait ends at the watchdog limit minus a margin of
   clamp(limit/10, 250 ms, 5000 ms), so with the device still alive the outcome
   is `submit-refused` code 20 `cause=no-completion` (written by the main path,
   inside the limit), not `timeout`. A Map call that itself does not return
   (despite DO_NOT_WAIT), or a Flush that does not return, is a hang in the
   driver: `timeout` with phase `wait` or `flush`.
   Check: host (WAS_STILL_DRAWING before the wait deadline = poll again, at or
   after it = no completion; the deadline is below the limit by at least 250 ms
   for every limit in range); source (every Map call carries
   D3D11_MAP_FLAG_DO_NOT_WAIT).
9. A refusal surfaces as a device loss at a call other than Flush or Map (DXVK
   submits its own initialisation work when resources are made). Guard: any
   failing device call after the device exists is `submit-refused` when the
   call's HRESULT is DEVICE_REMOVED / HUNG / RESET / DRIVER_INTERNAL_ERROR or
   GetDeviceRemovedReason reports a failure; `setup-error` (50) when the device
   is alive; a Map that fails with another error is `submit-refused`
   `cause=map-error` with its HRESULT (the submitted work was not handed back).
   After Flush, GetDeviceRemovedReason failing is `submit-refused` phase `flush`.
   Check: host (each combination; cause names by HRESULT).
10. The program draws on the wrong adapter (WARP, Basic Render, another GPU, an
    older Aurora DLL) and passes. Guard: the adapter is chosen by its KMT DX11
    user-mode driver file name (D3DKMTQueryAdapterInfo KMTQAITYPE_UMDRIVERNAME,
    KMTUMDVERSION_DX11, through System32 gdi32.dll, metadata only), which must be
    exactly `<System32>\DriverStore\FileRepository\<one folder>\AuroraD3D11Triton.dll`
    (ASCII case-insensitive, no `/`, no `.` or `..` folder), and the adapter
    must not be a software adapter. Exactly one such adapter, else `no-device`
    (`cause=no-adapter` or `cause=ambiguous`). Check: host (the path rule: the
    real form, case folded, other base names, AuroraD3D11.dll, look-alike
    suffixes, a nested folder, System32 itself, a prefix-only folder match,
    `..`, `/`, empty; the adapter count verdict).
11. The device is made on another adapter than chosen, or not by our DLL from
    that path. Guard: after creation the device's adapter LUID (IDXGIDevice ->
    GetAdapter -> GetDesc) must equal the chosen LUID, the feature level must be
    11.0, and the loaded AuroraD3D11Triton.dll's path must equal the KMT path;
    else `no-device` (`cause=luid-mismatch`, `feature-level`, `dll-not-loaded`,
    `dll-path-differs`). Check: host (the path compare used for it).
12. Microsoft's runtime is not the one loaded (a dxgi.dll, d3d11.dll,
    d3dcompiler_47.dll or gdi32.dll planted beside the program, or one of the
    chain's DLLs already in the process). Guard: the four are loaded by full
    System32 path (GetSystemDirectoryW) with LoadLibraryExW
    LOAD_LIBRARY_SEARCH_SYSTEM32 and each module's own path is checked after the
    load; before any load, none of d3d11.dll, dxgi.dll, d3dcompiler_47.dll,
    AuroraD3D11Triton.dll, dxvk_d3d11.dll, dxvk_dxgi.dll, vulkan-1.dll,
    vulkan_asahi.dll may already be loaded (`setup-error cause=preloaded`). The
    program does not change the process's DLL search order (dwm.exe does not
    either). Check: source (no bare-name LoadLibrary; the module-path check).
13. A process environment variable left by the sheet changes the chain.
    Guard: refuse to start (50, phase `environment`, the variable's name in the
    file) if any of HONEYKRISP_RT_DEVICE, DXVK_*, VK_ICD_FILENAMES,
    VK_DRIVER_FILES, VK_ADD_DRIVER_FILES, VK_LAYER_PATH, VK_ADD_LAYER_PATH,
    VK_LOADER_*, VK_INSTANCE_LAYERS is set, even to an empty value.
    VK_ADD_DRIVER_FILES, VK_LAYER_PATH and VK_ADD_LAYER_PATH are refused as a
    conservative choice (the ruling left them open): each adds a Vulkan driver
    or layer search path. Names compare ASCII case-insensitively over the whole
    Win32 environment block; for the exact names Windows' own lookup
    (GetEnvironmentVariableW, as DXVK and the Vulkan loader use) is asked too,
    so a name Windows folds to a refused one is caught. The program sets nothing
    in its environment (the DLL itself sets HONEYKRISP_RT_DEVICE on admission,
    after this check). Not refused (outside the ruling's list): MESA_*, AGX_*,
    VK_IMPLICIT_LAYER_PATH, VK_ADD_IMPLICIT_LAYER_PATH, ENABLE_VULKAN_*.
    Check: host (each exact name; each prefix; lower and mixed case; empty
    value; names that only look alike: `VK_ICD_FILENAMES2`, `DXVK`, `XDXVK_X`,
    `MY_VK_LOADER_X`; `=C:` drive entries; the block scan finds a refused entry
    anywhere and none in a clean block); source (main.c calls no
    SetEnvironmentVariable, _putenv or _wputenv).
14. The program is run under another name, so the DLL's gate refuses and the
    run reads as a confusing `no-device`. Guard: the program's own image base
    name must be AGXW_AGREE_TEST_IMAGE by the gate's rule (after the last `\`
    or `/`, ASCII case-insensitive), else `setup-error cause=image-name`.
    Check: host (exact, case folded, either separator, a suffix, a prefix,
    empty).
15. The pattern passes by accident (a cleared target equals the pattern, or the
    read-back is of a texture that was never drawn, or the draw covered the
    whole target). Guard: the target is cleared to (16, 32, 48, 255), the draw
    covers the left half only (viewport 32x64) with (x*4, y*4, 64, 255) from
    SV_Position, and EVERY pixel of both halves is compared.
    Check: host (no left-half expected pixel equals the clear colour; a perfect
    image passes; a clear-only image gives 2048 differences first at (0,0); a
    whole-target draw gives 2048 first at (32,0); one wrong pixel or one wrong
    alpha is found at its place; row padding is ignored; the first difference is
    in row-major order).
16. A mapping that cannot hold the image is read past its end. Guard: pData
    NULL is `readback-differs` with no compare; a RowPitch below 256 or above
    65536 is `readback-differs` with no compare. Check: host.
17. The result text is damaged by what a driver returns (a path or a compiler
    message with newlines, an overlong message) or does not fit its buffer.
    Guard: control characters in any value become `?`; the message is cut at
    240 bytes and the DLL path at 1024 bytes; the formatter never writes past
    its buffer and reports an overflow instead of cutting silently.
    Check: host.
18. The exit code or first word is not the one in the table. Guard: one mapping
    function in the core used by every writer. Check: host (every outcome's code
    and word; all words distinct; the first line's exact form).
19. The program shows a window or touches the desktop. Guard: console
    subsystem, no window, no swap chain, no present, graphics only (no compute
    shader, no UAV). Check: source (no CreateWindow, SwapChain, Present,
    CreateComputeShader, UnorderedAccess); build (subsystem console; imports
    only kernel32 and the CRT).
20. A teardown hang after the result is written (DXVK waiting for an idle GPU
    in its release or detach code) turns a written result into a hang. Guard:
    the program never returns from wmain and never calls exit or ExitProcess;
    once the file is in place it ends with TerminateProcess(own process, code).
    COM objects are not released (the kernel cleans up at process end).
    Check: source.
21. The result file location is not writable or not where the sheet looks.
    Guard: `--out <file>` is mandatory, given once, non-empty, at most 1024
    bytes; no other arguments; failure to prepare it is 50 and the reason goes
    to stderr (no file can be written then). Check: host (argument rules).
22. The program is a stale or foreign build. Guard: it carries
    AGXW_PACKAGE_VERSION_MARKER exactly once (with its NUL) and prints it in the
    result; the build is reproducible (PE timestamp = SOURCE_DATE_EPOCH, or 0
    without it). Check: build (marker count, timestamp, two builds equal).
23. The first run on the machine, lift switch off: the expected result is
    `submit-refused` (code 20) within the time limit. Check: machine.
