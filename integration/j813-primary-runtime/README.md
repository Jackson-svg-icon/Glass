# Primary resource reopen candidate

This candidate preserves the existing standard allocation ABI. Triton reopens an exact `PRIMARY|DIRECT_SCANOUT|SHAREABLE|NO_CPU_MAP` allocation through the runtime's local allocation handle, passes the private linear-image flag to the unchanged DXVK backend, and verifies the resulting Vulkan offset, pitch and size. It retains the borrowed texture/device lifetime and never substitutes an NT handle, donor or newly allocated backing for this primary. The ordinary non-primary path is unchanged. A failed import that returns a texture releases it.

Mesa records the `NO_CPU_MAP` fact from successful authoritative KMD metadata queries for local and external imports. Its map path checks the pool's exact allocation identity and refuses the prohibition before `Lock2`. This is internal metadata, not a wire or KMD ABI change. No UMD opt-in, v6 producer ownership check, unified activation gate or KMD allocation guard is removed.

The supported reopen shape is one 2D BGRA/BGRX UNORM or SRGB image, one sample, exact `width*4` pitch and a 64 KiB rounded allocation. The existing descriptor format supplies width/height/format; imported Vulkan memory requirements must fit that same allocation. General unaligned pitches, planar formats, multisampling and CPU-visible primary imports remain unsupported. No tight-stride lowering was added: the J813 2560-pixel row already has 128-byte alignment.

## Evidence and reproduction

`FAILURE-MODEL.md` predates the production changes. `run.py` compiles actual Triton allocate/open/destroy functions, actual Mesa borrowed-import/map/free bodies and the real allocation pool/contract. Windows runtime callbacks, COM, Vulkan layout queries, GPUVA adoption and OS effects are modeled. The actual backend implementation is source-bound, not executed by the host replay.

Run with the pinned Mesa checkout and a new output directory:

```sh
python3 integration/j813-primary-runtime/run.py \
  --mesa /Users/mcruz/.codex/worktrees/j813-primary-runtime-mesa/j813-g17-windows \
  --out /absolute/new/e2e-directory
```

The selected `build/primary-runtime/e2e-dev-03/result.json` contains 76 successful lifecycle checks, a compiled predecessor failure and four targeted omission failures (linear role, row pitch, map refusal and failed-import release). The initial extractor compile failure and earlier evidence are preserved. Native UMD receipts come from `build-umd.py --out /absolute/new/build-directory`; the Mesa recipe, environment, source/tool hashes, compiler dependencies and generated-input hashes are recorded in its component receipt. The local SDK and host runtime are not hermetic attestations.

## Integration and physical qualification

This is a component candidate for the separately owned unified display work. It is not an installed package and does not enable DWM. Keep the native .23.2 baseline and frozen .24/.25 evidence unchanged. Before hardware, combine this candidate with reviewed canonical primary provisioning, CPU/GPU/DCP ownership and unified startup, then review the exact resulting package.

The first hardware campaign must preserve an offscreen native control, then create and reopen one real primary through standard runtime callbacks. Record that both views name the same KMD allocation and canonical backing, validate measured row/layout and the actual GPU output, and show that accidental CPU-map requests are refused. Present only after genuine GPU retirement; prove the D590 predecessor retires before releasing or reusing its lease. Destroy the reopened view and creator in both valid orders without deallocating the other's ownership. Capture journal faults, outstanding references and exact cleanup. A working offscreen control alone cannot qualify primary sharing, scanout or DWM.
