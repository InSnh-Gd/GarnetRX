# Garnet AppleGVA Bridge (`GarnetVADriver.bundle`)

`GarnetVADriver.bundle` is a macOS `AppleGVA` vendor bundle installed under `/Library/GPUBundles/` that routes `AppleGVA` H.264, HEVC (8/10-bit and HEIC tile), and H.264 encode clients onto Garnet's shared RADV Vulkan Video VCN 5.0 engine (`src/garnet-vt/`).

It shares `/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib` instead of embedding a duplicate RADV binary, and keeps AV1/VP9 decode on `GarnetVideoDecoder.appex` (`MediaExtension`) and in-process `libgarnetvt.dylib`.

## Discovery and Loading

On macOS 26.7.2 (`x86_64`), `AppleGVA.framework` searches `/Library/GPUBundles/` before `/System/Library/Extensions/`, so no Sealed System Volume (SSV) modifications are needed:

1. `AppleGVA` enumerates GPU `IOService` entries via Metal (`MTLCopyAllDevices`) or `IOGVACodec`.
2. It reads `IODVDBundleName` (`"GarnetVADriver"`) and loads `/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver`.
3. It checks `IOVARendererID` against the AMD renderer ID whitelist (`0x01020000`) and resolves `AVD_CreateAVDAccelerator` and `AVD_DestroyAVDAccelerator`.
4. Inside `VTEncoderXPCService*`, VideoToolbox's `MTLCopyAllDevicesWithObserver` loads `GarnetMetal.bundle` -> `libgarnetvt.dylib`, registering H.264, HEVC (8/10-bit B-frame), and AV1 encoders at `VTRating = 1000`. `GarnetVADriver.bundle` also registers encoders idempotently if loaded inside `VTEncoderXPCService*`. The first session of a program that has not loaded Metal is chosen earlier and encodes H.264 through AppleGVA and this bundle; see `docs/decisions/video-and-media.md`, section 8.

## Required IORegistry Keys (`garnet-gva`, kill-switch `garnet-gva=0`)

When VCN 5.0 is healthy and `garnet-gva` is enabled, `Garnet.kext` publishes:

- `IODVDBundleName` (`OSString`): `"GarnetVADriver"`
- `IOVARendererID` (`OSNumber`, 32-bit): `0x01020000`
- `IOVARendererSubID` (`OSNumber`, 32-bit): `3`
- `IOGVACodec` (`OSString`): `"AMDVCN2"`
- `IOGVAHEVCDecode` (`OSString`): `"1"` or `"2"` plus `IOGVAHEVCDecodeCapabilities` (`OSDictionary`)
- `IOGVAHEVCEncode` (`OSString`): `"1"` or `"2"`, `IOGVAHEVCEncodeCapabilities`, and `IOGVAH264EncodeCapabilities` when encode is enabled

## Safety and Concurrency Design

- **Lazy RADV session acquisition**: `AVD_CreateAVDAccelerator()` validates ABI/kernel health without opening a Vulkan device. RADV/Vulkan Video device acquisition is deferred to `CreateContexts` with refcounted teardown once the last active context and fence token retire, so capability probes (`avconferenced`, `mediaanalysisd`, Finder) hold no GPU sessions.
- **Per-context buffer pools and locking**: Each `garnet_avd_data_path` is guarded by `dpLock`, buffer pools are isolated per context so concurrent HEIC tile decodes cannot clobber sibling pools, and `GetFunctionParameter(0x0b)` returns the verified Navi tile/canvas alignment payload (`32`, `2`, `4096`, `64`, `64`, `4096`, `2304`/`4320`).
- **Bounded safe memory reads**: All `codecParams`, `picParams`, `feedbackOut`, and H.264/HEVC slice-table pointers are read through `garnet_avd_safe_read()` (`vm_read_overwrite(mach_task_self(), ...)` on macOS, injectable hook on Linux), failing closed with `GARNET_AVD_ERR_BAD_PARAM` on bad or stale pointers.
- **Strict codec filter**: Only H.264 decode, HEVC/HEIC decode, H.264/HEVC encode (when enabled), and NV12 post-processing are routed. DRM (`domain = 0x80` commands), VP9, AV1, MPEG-2, VC-1, and JPEG are rejected.

## Building on macOS

With Apple Command Line Tools and a locked Mesa Vulkan include directory (`VK_INCLUDE`):

```bash
make -C src/garnet-va-gva VK_INCLUDE=/path/to/mesa/include
```

Install the signed bundle to `/Library/GPUBundles/GarnetVADriver.bundle` (`root:wheel`, `0755`/`0644`).

## Offline Host Tests

Runs on Linux or macOS under ASan and UBSan without macOS frameworks:

```bash
make -C src/garnet-va-gva/tests test
```
