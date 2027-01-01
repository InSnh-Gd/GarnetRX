# Changelog

All notable user-visible changes to Garnet are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and GarnetRX (`InSnh-Gd/GarnetRX`) adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html) across three branches: `stable` (`0.2.x` maintenance), `main` (`0.3.0+` active release line), and `cutting-edge` (`0.4.0-alpha` pure-native `NativeMetal-AMD` track).

## [Unreleased — `cutting-edge`]

- DisplayPort 2.1 monitors can now use UHBR13.5 (54 Gbit/s). 4K at 160 Hz with 10-bit color then runs without compression (DSC). Cables that report only UHBR10 may also use it, unless they are active cables. The driver no longer tries a faster rate than the connector of the graphics card supports, and returns to UHBR10 if UHBR13.5 does not train.
- Fixed the AuxKC installation of `0.4.0-alpha`, which stopped with "Failed to bind `_thread_call_cancel_wait`". The fan control used a kernel function that macOS reserves for its own drivers. The build now rejects such functions.
- System Settings now offers the Variable refresh rate on DisplayPort monitors that describe their fastest mode in the DisplayID 2.0 format. macOS does not read this format, so the option was missing although the driver supported it. macOS does not offer it over HDMI.
- Fixed a red color cast in HDR on some monitors after the color depth or another display setting changed. macOS repeats the current brightness, contrast and volume at such a change, and these monitors change their colors when they receive a contrast setting, even an unchanged one. The driver no longer sends values the monitor already has.
- Blender: GPU rendering with Cycles works. Before, nine of its shaders did not compile and the render waited forever.
- Programs with many or very large shaders no longer fail after 32 MB of shader code. Every program that uses Metal now also reserves 56 MB less video memory.
- Very large compute shaders compile once instead of up to three times for different grid and threadgroup sizes.
- Shaders with very long calculations no longer crash programs that create pipelines on background threads.
- Metal pipelines now compile in parallel, and a program can keep drawing while its shaders compile.
- Fixed `dispatchThreads` with a grid that is not a whole number of threadgroups for kernels that use SIMD-group functions: they failed to run. The last threadgroup now also reports its real size. Added `[[dispatch_threads_per_threadgroup]]` and the matching SIMD-group and quad-group counts.
- Added Metal textures over a buffer in the extended-range 10-bit formats (`bgr10_xr`, `bgra10_xr`).
- Security: Garnet.app, `garnetctl` and `install-native.sh` now verify and install a private copy of the payload. Before, a program of the same user could replace a file between the verification and the copy, and that file was installed as root.
- Fixed image recognition in macOS (Vision, photo analysis), which failed with "espresso error: -1". The driver refused buffers and textures whose memory a program had offered for reuse (`makeAliasable`), although Metal keeps them usable.
- Reading the results of a compute shader from a large Shared buffer is now over 200 times faster (16 MiB: 12 ms instead of 3 s). The driver moves such a buffer to system memory when the program first asks for its CPU pointer.
- Fixed H.264 encoding in command-line tools and background services that do not use Metal. Their first video had one good frame followed by empty ones and could not be played. Key frame interval, bit rate and profile are now respected there too. This path is also 3 to 5 times faster.
- Fixed black frames in some H.264 videos: those that change encoding parameters between key frames, and those with custom quantization matrices.
- Fixed black frames and decoding errors in some HEVC videos: those with temporal layers, spliced streams (BLA pictures), hidden pictures and PCM blocks.
- Metal 4 commit feedback handlers now run on the `feedbackQueue` of the command queue descriptor.
- Metal 4 programs that draw into a window no longer crash at the first frame. The driver refused the drawables of `CAMetalLayer`.
- Fixed garbled contents when a program used a shared surface as `r32`, `rg16`, `rg11b10` or `rgb9e5` texture.
- The driver log of a boot whose desktop crashes is now saved to `/Library/Logs/Garnet/driver-failed-boot.log` before the recovery restart, and the diagnostics export includes it. Error messages of the Metal driver are readable in the system log. When a graphics or compute queue stalls, the log also names what the GPU was waiting for and the last commands it read.
- A program whose graphics work never ends no longer takes the whole desktop down. Since 0.4.0-alpha the driver blamed WindowServer, which only waited behind that program, and stopped all GPU work until reboot. Now the program gets an error after about 2.5 seconds and everything else goes on.
- A compute job that never ends is now stopped when its program quits. Before, it kept running and no other program could get its own GPU queue until reboot.
- When a job of WindowServer itself stalls, the driver resets that queue instead of stopping the GPU for good.
- Fixed wrong colors followed by a sudden restart when a program ran a single compute task of more than about two seconds. The driver took the waiting desktop for a GPU hang and stopped all GPU work. The desktop can still pause while such a task runs.
- Fixed a rare hang at the boot progress bar. The display and accelerator drivers could block each other and every other driver that loaded at the same moment.
- Fixed windows and animations becoming slow after the Mac had been in use for a while. Background processes such as the icon service kept every small surface they had drawn, until a kernel table shared by all programs was full; from then on the CPU copied each window and each displayed frame. The surface caches are now limited by count and age, the table holds four times as many surfaces, and a surface that cannot get shared video memory is used in place instead of copied.
- Fixed new Metal buffers sometimes holding the contents of a buffer the program had released before. Metal defines them as zero.
- WindowServer needs about 8% less CPU time for window animations.
- Window animations are about 9% smoother: Core Animation no longer waits for the GPU several times per frame.
- Fixed purged Metal resources staying marked as empty forever. Programs that keep a purgeable cache rebuilt it on every use.
- Fixed passes that read a buffer getting old data when the vertex, mesh or tile shader of the pass before had just written it.
- Fixed a small memory leak for every shader function created with function constants.
- WindowServer no longer keeps up to 192 MB of recording memory after window animations; it grew by a few MB per animation.
- Release builds of the Metal driver are now optimized with a profile of real shader compiles and Metal workloads.
- `garnetctl verify --video` now encodes and decodes a short H.264 and HEVC clip on the GPU and compares the pictures. Before, it always skipped this check because the test program was not part of any release.
- `garnetctl verify` no longer reports the Metal self-check as passed when macOS runs it on another GPU. `mtlprobe-direct` now honours `GARNET_METAL_BUNDLE`; before, it always checked the installed driver.
- When the GPU firmware refuses to reset the direct queue of a program that quit or hit a page fault, the driver now removes that queue normally instead of giving it up. After a page fault, giving up stopped all GPU work until reboot.
- A GPU page fault in one program no longer restarts the Mac. The driver removed the program's queue with a request meant for a different kind of queue; the GPU firmware refused it and then failed itself.
- Programs start faster: the first Metal pipeline of a program took 0.17 s when the shader cache was large, because every program read the whole cache folder once. Now one program a day does.
- Programs that create the same render pipelines again and again no longer use more and more video memory.
- Programs no longer crash when they read `requiredThreadsPerThreadgroup`, `shaderValidation` or `allocatedSize` of a compute pipeline, or the sparse tier or compression type of a buffer or texture.
- Compute pipelines now report the threadgroup limit that a kernel declares with `max_total_threads_per_threadgroup` or `required_threads_per_threadgroup`.
- After a page fault the program now gets an error. Before, the faulty job was reported as finished and the next one waited forever.

## [0.4.0-alpha] - 2026-12-30

Pre-release of GarnetRX `0.4.0-alpha` (`cutting-edge` branch). Compared against `main` (`0.3.2`, `1587784c`), replaces `metal2vulkan` and bundled RADV inside `GarnetMetal.bundle` with the pure-native `AIR -> NIR -> ACO -> PM4` Metal compiler and runtime backed by [MarklarLabs/NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) and pinned Mesa `garnet-native-metal-amd` (zero `metal2vulkan` and zero runtime SPIR-V inside `GarnetMetal.bundle`; RADV remains standalone in `/Library/GPUBundles/GarnetVulkan.bundle` for native Vulkan 1.4, Zink OpenGL 4.6, OpenCL 1.2, and VideoToolbox/MediaExtension).

### Upgrade notes
- Install the user-space payload and kexts together, update OpenCore `EFI/OC/Kexts/`, and reboot. `'GRNT'` ABI remains `2.2`, `metal_ops` is ABI `7`, `display_ops` is ABI `3`, bundle build is `40000`, and Apple kext version is `0.4.0d220`.
- `GarnetMetal.bundle` no longer embeds `libvulkan_radeon.dylib` or `libgarnet_m2vrt.dylib`. Standalone RADV installs to `/Library/GPUBundles/GarnetVulkan.bundle` so sandboxed processes (including Safari's `WebKit.GPU`) can load it for hardware video decode.
- Compared against `main` (`0.3.2`), both installers now also place CA-signed `garnet-shader-prewarm` in `/Library/Application Support/Garnet/native/` and verify `AMFIAnchor.kext` and detached `optional/GarnetRecover.efi.p7s` CMS signatures against the pinned Root CA before writing to the EFI System Partition.
- Pure-native background `.metallib` pretranslation remains opt-in (`GARNET_NATIVE_PRETRANSLATE=1`) in `0.4.0-alpha` until compiler execution is decoupled from `runnerMutex`.

### Added
- **Pure-native Metal compiler and runtime (`GarnetMetal.bundle`)**
  - Direct `AIR -> NIR -> ACO -> PM4` pipeline via `MarklarLabs/NativeMetal-AMD` (`nm::air`) over MES 12.1 user-mode queues (UMQ) and SDMA 7.0: Metal 2/3/4 compute and 3D rendering, Metal 4 tensors via argument buffers and packed 4-bit tensors, MPSGraph NHWC Conv2D acceleration via pure-NIR GFX12 WMMA, hardware ray tracing (BVH8, analytic curves, motion blur), mesh/object shaders, tessellation, tile shaders, render ICBs (including patch commands), programmable sample positions, raster order groups, border colors, large points, dynamic libraries, visible function tables, native shader logging, `GRBA` v3 disk shader cache + root-safe `garnet-shader-prewarm`, MetalFX / FidelityFX FSR 3 (`GMNIRB1`), XR10 (`w30r`) / HDR, and offline `GMNIRB1` AI/WMMA kernels (FP8 E4M3 `102.15 TFLOP/s`, FP8 E5M2 `101.58 TFLOP/s`, UINT8 `99.02 TOPS`, FP16 `31.90 TFLOP/s` FP32-acc on RX 9060 XT).
- **Hardware JPEG 5.0 decode**
  - Wired the VCN 5.0 JPEG JRBC hardware ring (`garnet-jpeg=0` kill-switch), SMU power-gating, and VideoToolbox / VA-API hardware JPEG decode path.
- **OverDrive V2, telemetry, UMQ diagnostics, and `Garnet.app` controls**
  - Added OverDrive V2 undervolt-only GFX VF tuning (clamped to `-120 mV..0 mV` within board limits), GFXCLK offset, soft GFXCLK bounds preserved across idle transitions, Smart Busy Boost gating, and dual anti-brick rollback (two unclean boots or GPU reset reverts to stock; `garnet-od=0` kill-switch).
  - Added an unprivileged read-only telemetry user client (`'GRTM'`), versioned `libgarnetctl` C ABI + `SMAppService` privileged XPC helper daemon, a hideable menu bar HUD with foreground-app SMU profile switching, `garnet://` URL routing, `beta` release channel support, `garnetctl telemetry --json`, and a per-app `GARNET_MPS_FP32_MODE=exact` toggle.
  - Added unprivileged read-only per-queue MES UMQ snapshot diagnostics (`kGarnetUcGetUmqSnapshot = 30`, `RDNA4_UC_ABI_MINOR = 2`, `'GRTM'` allowlist) exposed via `garnettest umqstat` and `garnetctl umq-status [--json]`, plus per-kernel GPU execution timing.
- **Display, kernel, and packaging/security**
  - Added SDMA 7.0 kernel timeline syncobj support, periodic HDCP link-integrity timer with parameterized DP `CP_IRQ` forwarding, 5120×1440 DisplayID timing preference with checksum-invariant DTD swap, and parameterized HUBP console fallback for PCIe ReBAR relocation.
  - Wired `garnet-shader-prewarm` end-to-end into payload packaging, CA signing, signature verification, `Garnet.app` installation, and uninstall cleanup; added detached CMS `GarnetRecover.efi.p7s` signing and pre-EFI Root CA signer verification for `AMFIAnchor.kext` and `GarnetRecover.efi`; added `NativeMetal-AMD` fetching in `tools/rdna4/fetch-deps.sh`.

### Changed
- **Compute, memory, and compiler performance**
  - Lifted RX 9060 XT Metal compute benchmark score from ~120,000 on `main` to ~145,000 across the pure-native `AIR -> NIR -> ACO -> PM4` compiler/runtime and memory/scheduling improvements below.
  - Raised the per-buffer host-import cap to 4 GiB and unified the wired system-RAM cap to `RAM / 2`, and split `KGQ` (2 s) vs non-WindowServer `KCQ` (30 s, `garnet-compute-hang-ms`) hang thresholds.
  - Mapped large Metal buffers with 2 MiB GPUVM pages (up to 1.7x faster scattered memory reads) and restored 2 MiB pages at GPU virtual addresses previously used for 4 KiB system-memory mappings (recovering up to 73% random-access loss).
  - Selected GPU-friendly threadgroup shapes automatically for kernels whose output does not depend on threadgroup dimensions (up to 1.6x faster image filters; `GARNET_THREADGROUP_SHAPE=0` disables).
  - Ran Managed buffer uploads/readbacks inline inside command buffers, tracked per-buffer GPU dirty ranges for Managed `synchronizeResource:` readbacks (failing closed to full readback on render/indirect/pointer/heap/texture-view/unknown writes), fused `<= 2 MiB` Managed dual-copy transfers into adjacent Compute UMQ command buffers (`GARNET_NATIVE_COMPUTE_BLIT=0` disables), and checked each Managed buffer once per batch instead of once per dispatch.
  - Migrated unexposed `>= 64 KiB` `MTLStorageModeShared` VRAM readback targets to `HOST_CACHED` GTT before exposing CPU or GPU pointers (`GARNET_SHARED_READBACK_GTT=0` disables), added an SSE4.1 `MOVNTDQA` streaming read fallback when SDMA readback is unavailable, cleared recycled Private buffers asynchronously (cutting busy-GPU Private buffer allocation from ~6 ms to microseconds), and enabled GFX12 hardware primitive binning by default (up to 2x faster high-overdraw 5K rendering; `GARNET_NATIVE_HW_BINNING=0` disables).
- **WindowServer smoothness, scheduling, and power**
  - Lowered the WindowServer idle-DPM animation threshold (`24 -> 18` submits per 250 ms) and lifted the idle clock cap directly once sustained GFX user-queue work is confirmed across two checks.
  - Reduced compositor lock contention and per-frame CPU work: destroyed recycled BOs outside `PureVramRecyclePool::mu_` (15 s idle reap), moved selector-60 `IOSurface` sync/publish ioctls outside `runnerMutex`, merged repeated private-target render passes (~1/3 fewer GPU submissions), recycled encoder pools (>32 passes) and binding slots, reused compressed layer textures, cleared only used stage-table slots, and kept WindowServer's main thread out of submissions (improving 5K 160 Hz Show Desktop restore smoothness from ~58–73 FPS to ~74–80 FPS).
  - Shortened MES user-queue gang quantum and kept background fence polls short with kqueue critical timers so multi-process contention no longer halves compute throughput or adds ~26 ms latency to small jobs.
- **Standalone Vulkan**
  - Moved the shared RADV library (`libvulkan_radeon.dylib`) to `/Library/GPUBundles/GarnetVulkan.bundle`.

### Fixed
- **Compiler (`MarklarLabs/NativeMetal-AMD` and Mesa)**
  - Fixed a Blender compute shader infinite hang caused by a non-strict block dominance self-cycle in `opt_phi_web_single_val`.
  - Fixed GFX12 `s_delay_alu` merging across `s_wait_alu` (up to 1.5x faster dependent integer kernels) and preserved ray-query scratch lowering across `nir_shader_gather_info`.
- **Metal runtime and synchronization**
  - Fixed two command queues racing on a shared Managed buffer upload or reading stale data after another queue committed a synchronize waiting on an event.
  - Fixed framebuffer-fetch passes reading stale pixels, pixel-shader memory writes and heap/argument-buffer texture hazards, and textures over unaligned buffer rows losing GPU writes and stalling 0.2 s.
  - Fixed `GPUStartTime` covering the whole command buffer instead of only the trailing readback.
  - Stopped long GPU work from failing at 10 s while making progress (`GARNET_GPU_WAIT_TIMEOUT_MS`), deferred freeing timed-out command buffer memory until GPU completion, failed closed on GPU writes to read-only surfaces, and prevented active surfaces from falling back to CPU copies when the surface cache is full.
- **Kernel, display, S3, SDMA, UMQ, video, and tools**
  - Classified `w30r` surfaces as Apple XR10 instead of PQ ARGB2101010 in the display path, and quarantined S3 resume cleanly when post-UMQ KGQ EOP verification fails.
  - Enabled SDMA completion interrupts and idle SDMA queue migration on Navi 44 so long chains of large copies and multi-process workloads no longer stall or drop SDMA queues.
  - Stopped processes exiting with in-flight GPU work from leaking direct GPU queues until reboot, fixed compute staying stuck at 600 MHz after 4 s of idle time, and started the JPEG 5.0 engine with the right hardware registers.
  - Fixed `garnetctl telemetry` reporting 0 VRAM (requesting all 6 scalars and clamping `free_bytes` to `total_bytes`) and fixed `garnet-shader-prewarm` writing its shared cache when invoked as root.

### Known limitations and unverified scope
- `0.4.0-alpha` is an early `cutting-edge` pre-release; keep a working USB recovery drive, an untouched OpenCore `config.plist` backup, and `GarnetRecover.efi` installed before testing.
- Live Navi 48 (RX 9070 XT / RX 9070 / RX 9070 GRE) hardware verification, live OpenCL 1.2 hardware suite execution, bare-metal Intel VT-d (`AppleVTD`), live monitor HDCP encryption, DP 2.x UHBR MST, and passive DP++ / HDMI TMDS YCbCr 4:2:0 remain pending.
- Pure-native background `.metallib` pretranslation (`GARNET_NATIVE_PRETRANSLATE=1`) remains opt-in pending lock-free compiler decoupling.
- Live hot-unplugging of a secondary DisplayPort display while the primary HDMI display switches back from 60 Hz to 120 Hz can still trigger PCIe link-loss on RX 9060 XT.

## [0.3.5b1] - Unreleased

### Added
- **Kernel recovery and Metal quarantine gating**: evolved `RecoveryBudget` into a 3-entry sliding-window timestamp ring (`kRecoveryRefillNs = 10 min`, fail-closed on clock regression, `garnet-recovery-refill=0` kill-switch preserved), kept split zero-progress hang thresholds (`2 s` KGQ/WS-pending KCQ, `30 s` default tunable non-WS KCQ via `garnet-compute-hang-ms`) over existing `2 s` wait slices, added lock-safe `n1c_set_gpu_restart_callback()` / `n1c_notify_gpu_restart()` notifications fired outside ring/VMID/hang locks, and added a 3-attempt, 5-minute sliding-window `VkDevice` quarantine recovery gate in `GarnetMetal`: after a wait times out, a background probe (`gm_vk_try_recover`) lets the application submit again once every queue has drained.
- **Purgeable memory, selective S3 discard, and allocation accounting**: added singular UMQ-safe `ioaccel_res_set_purgeable()` (failing closed with `kIOReturnBusy` while UMQ-mapped, scanout-pinned, prepared, or under unlocked I/O, and reclaiming detached `Empty` VRAM outside `gResRegLock` and Ranks 0..4), quiesced S3 selective discard of non-scanout-pinned `Volatile`/`Empty` shared VRAM BOs (preserving all `NonVolatile` live and orphaned `gLiveSharedBos` ranges with DCC deduplication and reporting `kPurgeEmpty` post-wake), and `ioaccel_res_describe_allocations()` for per-PID and driver-private VRAM/GTT totals without double-counting aliased `sharedVramBo` handles.
- **Primary framebuffer PM overrides, additive attributes, and triage helpers**: overrode `maxCapabilityForDomainState`, `initialPowerStateForDomainState`, `powerStateForDomainState`, and `didTerminate` on `AMDGarnetPrimaryFramebuffer` without adding virtual slots; aligned `'pwrs'`/`'spwr'` while preserving `IOFramebuffer::setAttribute('powr')` base forwarding and wired `IOHibernate*`, `DarkWake`, `"startup-timing"`, and `"AAPL,gray-value"` handoff; added strictly additive `'dsdp'` (bounded `4..36 B` allowlisted SDP validator with privileged `"Garnet,SdpPacket"` ingestion, fail-closed non-zero scalar rejection), `'vrrs'`, `'fsrt'`, `'txni'`, `'hdcs'`, and `'tgst'` attributes; added direct-color `setCLUTWithEntries()` and DisplayPipe-armed HDR10 `setGammaTable()` no-ops; and exposed non-virtual `getTriageData()` / `getVrrStampInfo()` helpers.

### Fixed
- A shared surface emptied with `setPurgeable(Empty)` can be used again. It kept a buffer without memory, and every later import of it failed.
- Unloading the accelerator while the driver reports a GPU restart no longer uses freed memory.
- A DisplayPort dock or repeater that is slower than the display is now respected, so macOS no longer offers modes that the link cannot carry.
- A secondary HDMI 2.1 display goes back to TMDS on shutdown and restart, so firmware can show a picture on it.
- When a secondary display cannot start VRR, the primary display gets its low-power memory clock switching back instead of losing it until the next mode change.
- OpenCL kernels that take a struct larger than 128 bytes by value now build. Garnet reported a limit of 1024 bytes but refused them.
- A display mode that macOS prepares and applies more than 5 seconds later now reaches the screen. The hold watchdog dropped it.

### Changed
- Enforced the 5 s WSAA Defer watchdog (`kWsaaDeferMaxHoldNs`) under `fFbLock` and auto-cleared Defer on `'powr'`/`'pwrs'=0` and `'spwr'` sleep/shutdown/teardown while preserving `'vrsv'`, `"AAPL,boot-display"`, non-native HDR10 mode flags, `'vrr?'`, `'sHDC'`, `Garnet,HdrMetaV1`, fail-closed `'hdrm'` scalar rejection, and `depth 0/1` HDR10 signaling.
- Defined `GarnetMetalOps` ABI 8 (`reportGPURestart`, `describeDriverAllocations`, singular `setPurgeable`, `validateTransaction`, `triage`, `reportVRRStampInfo`, `systemWillSleep`, `systemDidWake`, `displayModeWillChange`, `displayModeDidChange`, `submitSwapCopy`) with documented sleep/wake and `IOGraphicsWorkLoop` lock rules.

## [0.3.2] - 2026-12-29

Stable release for `main`. Consolidates `0.3.2b2` and `0.3.2b3` along with display, audio, kernel recovery, Metal, VideoToolbox, OpenCL, MetalFX, installer, and security fixes.

### Upgrade notes
- Install the user-space payload and kexts together, update OpenCore `EFI/OC/Kexts/`, and reboot. `'GRNT'` ABI remains `2.2` and `libgarnet_m2vrt.dylib` remains ABI v2.
- Both installers now copy the signed `clspv` binary to `/Library/Application Support/Garnet/bin` (root-owned) and remove it on uninstall.
- Official release builds pin the build-time Root CA anchor into `Garnet.app` and `garnetctl`; upgrading between `0.3.2b3` and `0.3.2` signed by the same Root CA verifies automatically (build number `30204`).

### Added
- Shipped the `clspv` OpenCL C compiler (`optional/opencl/clspv`) built from pinned `clspv`, LLVM, and `SPIRV-Headers` revisions with the byte-offset miscompile patch applied. Release builds of `libgarnetopencl.dylib` run only the installed root-owned binary.
- Implemented the remaining OpenCL 1.2 API entry points, populated the full ICD dispatch table, and added support for 3D image sampler arguments, program-declared samplers, 1D/2D image arrays with defined layouts, and global work offsets with automatic NDRange splitting.
- Added a CI lock-order checker (`tools/ci/check-lock-order.py`) verifying global kernel lock acquisition order across `src/garnet/src/amd`, and an optional `libFuzzer` harness (`make fuzz` in `src/garnet-vt/tests`) for the H.264, HEVC, and AV1 frame planners.

### Changed
- `libgarnetopencl.dylib` now reads kernel argument layouts from `clspv` reflection metadata on the heap, passes work-group sizes as specialization constants, enables Vulkan device features declared by `clspv` output, reports 32 address bits, accepts build options written with a space, and reports all four event profiling timestamps from the host clock.
- Automatic GPU ring-reset budgets now refill one charge every ten minutes without a new reset (`garnet-recovery-refill=0` restores boot-lifetime latching), so unrelated faults spread across days no longer latch the GPU until reboot.
- Confirmed PCIe `0xFFFFFFFF` link-loss latches now log the triggering register, confirmation read, and PCI vendor/device ID.
- Updated `third-party/THIRD-PARTY-LICENSES.txt` with Lilu, VirtualSMC, and HDE notices for `SMCGarnetGPU.kext`, and aligned documentation around embedded BootKC firmware, standalone `GarnetHDAU.kext` / `SMCGarnetGPU.kext`, non-transactional `GarnetRecover.efi` recovery, and VCN 5.0 decode capabilities (removing stale Motion JPEG decode claims).

### Fixed
- **Display and audio**
  - Fixed single-HDMI boot, warm-reboot firmware handoff, and S3 wake: primary and secondary framebuffers emit the full `kIOPowerAttribute` sleep/wake sequence, `WSAA` rollback exits deferred state cleanly, S3 preserves `DCHUBBUB_ARB_DRAM_STATE_CNTL`, VCN holds DF C-state disallow across power transitions, shutdown quiesces HDMI 2.1 HPO FRL and SCDC `Config_1`/`TMDS_Config`, primary modesets detect mismatched UEFI OTG/OPTC/DSCL/HUBP geometry and hydrate boot HDMI state, and single-head resizes preserve live DET segments and update `OPTC_WIDTH_CONTROL`.
  - Accepted the legal DCN 4.01 DML 2.1 2-segment (128 KiB) DET floor (`kMinDmlDetSegs`) in the CRB planner and dual-display coexistence helpers so 1080p modes solved with `DET = 2` and `COMPBUF = 19` commit cleanly and shrink `COMPBUF` for secondary displays while keeping fallback secondary reservations at 3 segments.
  - Fixed secondary HDMI 2.1 FRL/DSC/ODM teardown ordering (stopping CVTEM EMP, HPO stream, and OTG before DSC/DSCCLK/ODM teardown and clock gate-off, guarding `DSC_TOP_CTRL`, skipping unclocked DIO audio registers on FRL, and preserving live primary `fHdmiPrior` transport/ODM state across unplug).
  - Enforced single DCN 4.01 HDMI FRL link encoder arbitration across mode lists, planning, switches, and rollbacks using atomic primary/secondary ownership mirrors, offering TMDS to a second HDMI 2.1 display.
  - Sent HDMI Forum VRR Video Timing Extended Metadata (VTEM) on `GENERIC6` (TMDS) and HPO `VPG4` EMP (FRL), restored `Ctrl4` on rollback / cleared it on disable, and gated AMD FreeSync SPD on sinks that declare it (or non-VTEM sinks).
  - Fixed DisplayPort link training and AUX handling: derived UHBR `HBLANK_MINIMUM_SYMBOL_WIDTH` from allocated stream payload slots, added 2-lane and 1-lane 8b/10b fallback after rate exhaustion, respected DPCD extended caps and deferred I2C AUX writes (50 ms retry), narrowed DPCD `0x0201` write-1-to-clear acknowledgements to the consumed `CP_IRQ` bit, and kept blanked or modesetting displays' AUX gated when attaching another display.
  - Corrected CVT-RB2 sync placement and four DMT modes, restored the PQ HDR curve when a flip switching it fails, and stopped the HDMI FRL FIFO before its encoder.
  - Halved the HDMI TMDS audio clock and N/CTS for live YCbCr 4:2:0 modes, retargeted the shared DCCG wall-clock DTO onto a remaining active display (HDMI first) on unplug/teardown, and waited longer for consistent `GarnetDisplayAudio` clock snapshots.
  - A DisplayPort dock or repeater that is slower than the display is now respected, so macOS no longer offers modes that the link cannot carry.
  - A secondary HDMI 2.1 display goes back to TMDS on shutdown and restart, so firmware can show a picture on it.
  - When a secondary display cannot start VRR, the primary display gets its low-power memory clock switching back instead of losing it until the next mode change.
- **Kernel, S3, and recovery**
  - Evicted and restored orphaned live shared VRAM BOs across S3 sleep/wake while deduplicating ranges by GPU MC address and preserving DCC metadata.
  - Recorded `ResIdentity` before dropping `gResRegLock` during IOSurface import and rechecked it before publishing the VRAM allocation, preventing bindings to freed and recycled resources.
  - Recorded SDMA user-fence sequence numbers on submission and drained in `n1c_bo_free()` before freeing even unmapped BOs used as SDMA user fences.
- **Metal, video, OpenCL, and MetalFX**
  - Locked `IOSurface` read-only before reading base/plane addresses in texture creation, synchronously drained `g_ioAccelVramCache`, `g_iosStagingCache`, and `g_ioAccelReclaimQ` alongside `g_impCache` on OOM reclaim, and logged warnings on `IOSurface` texture creation failures.
  - Moved committed Metal 4 command buffer state into its own submission object so apps can reuse the command buffer before the GPU finishes.
  - Preserved `-enqueue` submission order by reserving a queue gate at enqueue time and flushing `_heldCBs` before locking `_commitMu` (`GARNET_ENQUEUE_ORDER=0` disables; `WindowServer` keeps commit order).
  - Switched CPU waits to progress-aware waits (apps wait until completion, device loss, or two minutes without progress; `WindowServer` keeps short limits), fast-failed Metal 4 waits on faulted seqno pages, and avoided destroying fences after a segment timeout while the GPU may still signal them.
  - VideoToolbox: implemented H.264 adaptive MMCO operations 2–6 and SPS-allowed `frame_num` gaps, reported skipped HEVC RASL pictures after CRA seeks as dropped (and rebuilt the pixel buffer pool on full-range flag changes), fixed AV1 `SWITCH` frame `update_grain` parsing, and reset loop-filter deltas to defaults for lossless and intra-block-copy frames.
  - OpenCL: staged large buffer readbacks through coherent cached host memory (`GARNET_CL_STAGED_READ=0` restores direct reads), accepted 8/16-component vector args, `__local` sizes, `NULL` buffers, and empty NDRanges, rejected indivisible NDRanges, and preserved program state on failed rebuilds.
  - MetalFX: fixed ML frame generation (`GARNET_METALFX_BACKEND=mlfg`) motion vector direction and render-size scaling, and documented the plugin motion vector convention in `sdk/include/garnet_framegen_v1.h`.
  - OpenCL kernels that take a struct larger than 128 bytes by value now build. Garnet reported a limit of 1024 bytes but refused them.
- **App, installer, and security**
  - Enforced build-time Root CA payload signer verification across `Garnet.app`, `garnetctl`, and BootKC migration (pinning Root CA DER, SPKI, and SKID, rejecting `TRUST_ANCHOR_ENABLED=0` downgrades and ad-hoc signatures unless explicitly overridden, and verifying `GarnetMetal.bundle`, its inner dylibs, companion bundles, tools, and optional runtimes).
  - Fixed beta/rc manifest parsing and compact prerelease version parsing (`0.3.2b3 < 0.3.2`), warned about payload downgrades during install and leftover `amfi=`/`csr-active-config` settings after `restore-oc --strip-only`, and increased GitHub release queries from 30 to 100 entries.
  - Preserved user changes in CrossOver `cxbottle.conf` when undoing a bottle by reverting only Garnet's edits.
  - Scoped Vulkan uninstallation strictly to Garnet-installed files inside `/Library/Vulkan/{icd.d,lib}`, pruned uninstall and AuxKC rebuild backups to three, and warned when Steam is running so launch options can be cleaned afterward.
  - Restricted `recover-uninstall.sh` to run only the root-owned `garnetctl` instead of falling back to the user-writable copy inside `Garnet.app`.

### Known limitations and unverified scope
- Live hot-unplugging of a secondary DisplayPort display while the primary HDMI display switches back from 60 Hz to 120 Hz can still trigger PCIe link-loss on RX 9060 XT.
- Live macOS GPU execution of the OpenCL 1.2 hardware suite, bare-metal Intel VT-d (`AppleVTD`), live monitor HDCP encryption, DP 2.x UHBR MST, and passive DP++ / HDMI TMDS YCbCr 4:2:0 remain pending.

## [0.3.1] - 2026-12-25

Maintenance release for `main`. Core kernel, display, S3 sleep/wake, Metal, VideoToolbox, `Garnet.app` (including `GarnetCoreTests`), and recovery-uninstall paths were compiled on macOS and verified on an RX 9060 XT under Full SIP (`0x00000000`) with AMFI enabled; see "Known limitations and unverified scope" for remaining hardware gaps.

### Upgrade notes
- Install the user-space payload and the kexts together and update OpenCore `EFI/OC/Kexts/`, then reboot. The `'GRNT'` ABI remains `2.2` and `libgarnet_m2vrt.dylib` remains ABI v2.
- A Small-BAR install made by `0.3.0` has no Garnet marker in config.plist. If that config holds no Garnet kext or tool entry, the next configure records it as the pre-Garnet baseline and archives the old one.

### Added
- `Garnet.app` adds Simplified Chinese (`简体中文`) alongside English, following the system preferred language automatically with a live switcher in the sidebar footer and `View > Language`.
- On machines whose NVRAM does not survive a reboot, repeated failed boots now stop: the third boot keeps basic display output and leaves GPU acceleration off. Reinstalling, or `sudo garnetctl watchdog reset`, turns it back on.
- `garnettest accel sessstat 2` shows how many jobs queue resets dropped; page 256 plus the slot number shows one session.

### Changed
- Reorganized `Garnet.app` into three sidebar groups (`Overview`, `Cooling & Power`, `Display`; `Apps & Metal`, `Vulkan & OpenGL`, `MetalFX`; `Install & Updates`, `OpenCore & EFI`, `Diagnostics & Recovery`) and tightened copy across both English and Simplified Chinese views without dropping existing controls.
- Large VRAM buffers prefer 2 MiB placement, which lowers address-translation cost (`garnet-align2m=0` disables it). Private Metal buffers of up to 1 MiB are placed in VRAM slabs.
- Metal indirect compute dispatches no longer rewrite descriptors for each dispatch.
- Freeing memory, closing a program or going to sleep with more than 2 seconds of GPU work queued no longer resets the GPU queue. Garnet waits up to 30 seconds while work completes. `garnet-busy-drain=0` restores a single 2-second wait.
- Freeing a buffer or an SDMA ring that the GPU is still using can now return busy.
- Release builds (`RDNA4_RELEASE=1`) refuse a working tree with uncommitted changes and derive `GARNET_BUILD_UUID` from `VERSION.json`, `deps.lock` and the commit.
- `fetch-firmware.sh` fails on a firmware digest mismatch; `GARNET_ALLOW_FIRMWARE_DRIFT=1` stages the blob anyway.
- Both release workflows require successful Linux and macOS CI for the release commit. Linux CI also runs the SMC, HDA audio, release-gate and dependency-ABI suites.

### Fixed
- **Kernel**
  - Two programs submitting to the GPU scheduler or the security processor at the same time no longer overwrite each other's request.
  - An unanswered scheduler request when creating a compute queue, or when bringing it back after sleep, no longer frees memory the GPU may still use.
  - Two threads that notice the same stalled compute queue no longer reset it twice and drop newer work.
  - A memory mapping that fails because page tables run out no longer frees those tables before the GPU has forgotten them.
  - Copies that finish out of order on the SDMA queues no longer make a program look idle while an older copy still runs.
  - The VRAM pool, VMID and SDMA locks can no longer wait for each other in a circle.
  - One busy or failed reply from the power controller no longer turns fan control off until the next reboot.
  - Boot failures are now also counted after a `garnet-*` boot argument changes, and APFS Data-volume readiness checks the mounted filesystem ID (`f_fsid`) instead of firmlink-synthesized `va_fsid`.
  - S3 sleep/wake now preserves GFXOFF state and restores GFX12 Inline DCC VRAM buffers, hardware cursor state, and user-mode compute queues after D3cold wake; waking after a suspend the driver could not complete no longer continues on a GPU that lost its memory (`garnet-s3-lossy=0` restores the old behaviour).
- **Display and audio**
  - Fixed single-pipe HDMI modesets halving `DISPCLK`/`DPPCLK` when `allowOdmCombine` was set without an active 2:1 ODM partner (which caused `OPTC_UNDERFLOW` `status=11 diag=0x400` black-screen retry loops at `3840x2160@120Hz`).
  - HDMI links above 340 MHz get a full modeset when the display wakes, primary HDMI now falls back to FRL+DSC or 8-bpc TMDS (keeping HDR10 fail-closed at >= 10 bpc / YCbCr 4:2:0) when FRL training or high-bpc SDR TMDS fails, and dual-display hotplug/modeset holds DF C-state disallow and excludes secondary-owned pipes/resources so unplugging or re-plugging a secondary display no longer disrupts the primary screen.
  - Unplugging or sleeping with a second display on HDMI 2.1 FRL now releases the link clocks before powering the output off, ungates ODM partner domains and binds OPTC before CRB commit, and allows a plain HDMI monitor to be used on that connector afterwards.
  - A display started in an HDMI 2.1 FRL mode can change to a plain HDMI mode without staying black.
  - A display that cannot be powered off is left untouched, and a wake that cannot reprogram the hardware is retried instead of being reported as successful.
  - Brightness and volume changes made while the monitor bus was busy are written afterwards.
  - DisplayPort link repeaters are returned to transparent mode before 8b/10b training, and the DP 2.x MST enable is written to the correct register.
  - HDMI Forum sink data block parsing, CTA 8K and DCI 4Kp100 timings, DisplayID type II, V, VI and X timings and DisplayID 1.0/1.1 blocks.
  - Monitors without DDC volume respond to the volume slider and mute; 4, 6 and 8 channel outputs declare the HDMI channel order; invalid samples play as silence.
- **Metal and Vulkan**
  - Dispatches with more than 65,535 threadgroups in one dimension now run completely, including indirect dispatches and compute indirect command buffers.
  - Completion handlers run after a failed `commit`; a submit that fails with anything but out-of-memory quarantines the process's device.
  - An IOSurface whose write-back fails stays dirty and is written again.
  - Metal 4: CPU writes to Managed buffers (`didModifyRange:`) reach the GPU, and a command queue stops for good only when the device is lost.
  - Cached shaders are translated again after a translator update.
  - Shaders that ask whether a sparse texture tile is resident get the real answer again.
  - Vulkan / Mesa RADV (`3f2329e`): fixed `VK_ERROR_DEVICE_LOST` in `mpv` (`--vo=gpu` and `--vo=gpu-next`) and other Vulkan apps mixing Metal WSI dummy acquire semaphores with timeline syncobjs by removing the invalid single-sync-type shortcut in `vk_sync` (`can_wait_many` / `can_signal_many` / `can_reset_many`), implementing `DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE`, and waiting for pending GPU seqnos before signaling kernel timelines in `sync_transfer`.
- **Video**
  - AV1: reserved OBU types are ignored instead of failing configuration or decode, and `GarnetVideoDecoder.appex` logs decode failures with frame geometry for diagnostics. H.264/HEVC: reserved, unspecified and enhancement-layer NAL units are skipped.
  - Encoding: a picture that does not fit the output buffer fails instead of being truncated, and the next H.264/HEVC frame restarts from an IDR. Every accepted frame gets exactly one callback. Automatic levels pick the lowest level that fits the stream (Main tier).
  - AFMF: interpolated frames move content by the full measured distance; a slow motion analysis no longer waits a present semaphore twice.
- **Installer and recovery**
  - The pre-Garnet OpenCore baseline is kept current, also during BootKC migration, and restore disables entries whose kext files are missing.
  - Vaulted OpenCore installations are no longer modified.
  - Recovery uninstall works under Full SIP and reports and retries a failure. `GarnetRecover.efi` keeps a bootable config.plist while replacing it.
  - Uninstall finishes when a third-party AuxKC kext is missing from disk; the legacy AuxKC purge aborts when the AuxKC cannot be listed.
  - Incomplete system-disk rollbacks are reported, and install checks free space first.
  - `Garnet.app` runs a verified copy of `garnetctl` when asking for administrator rights.
  - A development build of `GarnetMetal.bundle` is refused by the installers and by release verification unless `GARNET_ALLOW_DEV_BUNDLE=1`.

### Known limitations and unverified scope
- Live `0.3.1` verification ran on an RX 9060 XT (Navi 44) under macOS 26 with Full SIP and AMFI enabled. Navi 48 live sign-off (`RX 9070 XT`, `RX 9070`, `RX 9070 GRE`) and bare-metal Intel VT-d (`AppleVTD`) remain pending.
- The DP 2.x MST enable needs a display with UHBR link rates, and live monitor HDCP encryption remains pending on silicon.
- Limitations listed for `0.3.0` still apply.

## [0.3.0] - 2026-12-22

Stable `0.3.0` release for RDNA 4 GPUs on macOS 26 (`main` branch). This release builds on `0.3.0b1` and `0.3.0b2` with sparse Darwin Vulkan entrypoint tables in Mesa RADV (eliminating 6,686 weak flat undefined imports and enabling `LC_DYLD_CHAINED_FIXUPS`), `GarnetMetal` cold-start optimizations, a `WindowServer` shared-timeline-waiter bypass, aligned LGPL-3.0 §4 notices, and `sync-version.py` parity for `src/garnet/src/garnet_version.h`.

### Upgrade notes
- **Upgrading from `0.2.x`**: `0.3.0` uses `'GRNT'` user-kernel ABI `2.2` and `libgarnet_m2vrt.dylib` ABI v2 (replacing the retired `libgarnetxlate.dylib`). BootKC users must update OpenCore `EFI/OC/Kexts/` alongside the app/bundle payload before rebooting (`Garnet.app` prompts with a one-click OpenCore EFI update).
- **Upgrading from `0.3.0b1` / `0.3.0b2`**: `'GRNT'` ABI remains `2.2` and `libgarnet_m2vrt.dylib` remains ABI v2. Update `EFI/OC/Kexts/` and the installed payload together and reboot; users who added `garnet-ip-dispatch=0` on `0.3.0b1` can remove it.
- **Full SIP users**: Temporarily unlock filesystem protection (`garnetctl sip unlock-fs` or `Garnet.app`), reboot, install `0.3.0` and update OpenCore EFI, reboot again, and re-lock Full SIP (`0x00000000`) afterward.
- **macOS Software Updates**: Disable Garnet (`garnet=0`) or uninstall it before installing any macOS update. Full-BAR users should switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if an update breaks Full-BAR booting).

### Changed and improved since `0.3.0b2`
- **Sparse Darwin Vulkan entrypoint tables in Mesa RADV (`f97ac816`)**: Replaced weak flat undefined entrypoint externs across all 10 Mesa-generated dispatch tables with archive-driven sparse Darwin tables, linked `Foundation` for `NSNumber`, and removed `-Wl,-undefined,dynamic_lookup` so Apple `ld64` emits `LC_DYLD_CHAINED_FIXUPS` instead of `LC_DYLD_INFO_ONLY` (`6,687 -> 0` flat-namespace binds; `6,760` B chained fixups vs `310,520` B bind table, `-97.8%`; `1,508/1,508` table slots preserved). On RX 9060 XT, `dlopen(libvulkan_radeon.dylib)` drops from `201.18 ms` to `2.84 ms` (`70.9x`), `MTLCopyAllDevices()` drops from `226.73 ms` to `25.80 ms` (`8.79x`), and System Settings ExtensionKit cold loads drop `41.7%–59.4%` (LockScreen `796 -> 323 ms`, ControlCenter `859 -> 501 ms`, Sound `576 -> 312 ms`). (c1417fc8)
- **`GarnetMetal` cold-start optimizations**: Restored bounded Mach-O `LC_UUID` reads via `pread()` (`O_NOFOLLOW`, 1 MiB load-command cap, thin 32/64 and fat/fat64 preferring `x86_64`, fail-closed) in `rdna4x_file_uuid()`, eliminating full-dylib mmap/SHA-256 hashing during enumeration; added `defer_pipecache_load` so `gm_open_radv_attempt()` loads and creates `VkPipelineCache` once without a redundant `vkMergePipelineCaches`; and deferred pretranslate worker `pthread` creation until the first enqueue while keeping pretranslation enabled by default (rolling back cleanly on first `pthread_create()` failure). On RX 9060 XT, cold `[dev newCommandQueue]` drops from `109.91 ms` to `7.53 ms` (`14.60x`) and combined cold probe (`MTLCopyAllDevices` + `newCommandQueue` + `newBuffer`) drops from `336.98 ms` to `34.30 ms` (`9.82x`). (260a2038, 335eda7e, 1977d693)
- **Metal, Vulkan, and compositor hardening**:
  - Bypassed the shared timeline waiter for `WindowServer` and failed closed to prevent compositor stalls. (5d54f4a7)
  - Wired `VK_EXT_depth_clip_enable` (`vkCmdSetDepthClipEnableEXT`) dynamic state and static pipeline fallback, tracking Metal depth clip separately from depth clamp across render, mesh, and EDS3 paths. (a77cceed)
  - Placed descriptor rings in GTT on Small-BAR configurations (`gm_desc_buffer.c`). (df0c17c9)
  - Failed closed on helper `vkEndCommandBuffer()` errors and stage binding allocation failures. (7e376c5b, 0a1dcd67)
- **Kernel diagnostics and version parity**:
  - Published the last VM fault tuple in IORegistry (`Garnet,LastVmFault{Client,Vmid,Ring,Data0,Data1,Count}`). (f88254f4)
  - Captured `IOAccelResource2` prepare failures in kernel state and `Garnet.app` / `garnetctl` diagnostics export, and logged BO allocation failure reasons and pool state in `garnet_vram_alloc.cpp`. (aeb079e1, a8b495b4)
  - Switched `GarnetAccel`, `GarnetPCIBarCompat`, and `SMCGarnetGPU` `kmod_info.c` to share `GARNET_KEXT_VERSION_STR` from `src/garnet/src/garnet_version.h`, and probed ESP preflight artifacts on the target host in `tools/rdna4/bootkc-sip-experiment.sh`. (2578feeb, dd608475, 469b7593, b64a1cd7)
- **Release engineering, compliance, and docs**:
  - Aligned LGPL-3.0 §4 notices in `third-party/THIRD-PARTY-LICENSES.txt` and `tools/rdna4/build-release-dmg.sh` to reference `libgarnet_m2vrt.dylib`, `garnet-v030-runtime`, and `tools/rdna4/build-m2vrt.sh`. (917f4b5c)
  - Updated `tools/build/sync-version.py` so `--sync-plists` keeps `src/garnet/src/garnet_version.h` (`GARNET_KEXT_VERSION_STR` and `GARNET_KEXT_BUILD`) aligned with `src/garnet/VERSION` and `Info.plist`. (81f7ddc9)
  - Clarified OpenCore ReBAR keys in `docs/rdna4/full-bar-aperture.md` (`Booter -> Quirks -> ResizeAppleGpuBars` vs separate `UEFI -> Quirks -> ResizeGpuBars`; 8 GiB `ResizeGpuBars = 13` is experimental comparison only) and disabled scheduled Cutting Edge pre-release runs. (ab2911e0, fb0641d1, e2c3b434)
- **Pre-release stability and fail-closed hardening**:
  - Isolated blocking `WindowServer` direct timeline waits onto a per-queue lazy serial `_directWaitQueue` (`QOS_CLASS_USER_INTERACTIVE`) off the global `retireQ`.
  - Recorded Managed linear-barrier commands before `submit_mu`, tracked drained dirty ranges by `buf->id` for rollback under `submit_mu` on helper/pre-submit failures, destroyed `upRb` on all terminal paths, and deferred Metal 4 `setLayout:GENERAL` until `linEnd == VK_SUCCESS`.
  - Failed closed on all 11 Set-0 dummy descriptor OOM paths (`gm_v4_stage_desc_oom`), tightened the EDS3 fallback guard, retried `EINTR` in `gm_macho_pread_exact()`, and moved lazy pretranslate worker spawn ahead of slot allocation.
  - Moved `n1c_bo_create()` failure `IOLog` calls outside `gVramPoolLock`/`s->lock`, incremented `prepare_depth` only on successful (`!failed`) `IOAccelResource2::prepare()` calls (logging untracked failures explicitly), added seqlock consistency for the IORegistry VM fault snapshot, and verified `GARNET_KEXT_BUILD` parity in `sync-version.py`.

### Known limitations and unverified scope
- **Navi 48 live sign-off**: `RX 9070 XT` (`rev 0xC0`), `RX 9070` (`rev 0xC3`), and `RX 9070 GRE` (`rev 0xC2`) `v0.3.0` live hardware sign-off remains pending (`RX 9070 XT` and `RX 9070` have community reports on earlier builds). `RX 9060` (`rev 0xC7`) and `Radeon AI PRO R9700 / R9700S` (`1002:7551`) remain experimental and untested on physical hardware; `R9600D` (`rev 0xC8`) is blocked.
- **Physical HDCP / FairPlay encryption**: PSP 14.0.2 ASD loads on Navi 44, and DCN 4.01 HDCP 1.4/2.3 controller wiring is present, but live DTM/HDCP TA invocation and physical monitor HDCP / FairPlay encryption remain untested.
- **Hardware IOMMU (`AppleVTD` / Intel VT-d `DMAR`)**: Physical passthrough over the 1 GiB `VMID 0` GART is verified on AMD AM5 (`Garnet,IommuStatus = "off-no-iommu"`); bare-metal Intel VT-d (`DisableIoMapper = false`) remains untested.
- **S3 GPUVM PT shadow restore, dynamic GTT / `IOBSD` BootKC checks, and passive DP++ / HDMI YCbCr 4:2:0**: Verified offline; live hardware re-testing remains pending.
- **Opt-in features**: `GARNET_NATIVE_PM4=1` and `garnet-runpm=1` remain opt-in (default off). Full SIP (`0x00000000`) cold-boot sign-off on the final release DMG is required before publishing.

## [0.3.0b2] - 2026-12-19

Maintenance beta of the `0.3.0` architecture series for RDNA 4 GPUs on macOS 26 (`main` branch). Compared against `0.3.0b1`, this release fixes the multi-SKU VBIOS-reserved VRAM attachment rejection reported in Issue #22, hardens S5 warm restarts after a latched `GPU declared HUNG` state, fixes two Navi 48 / single-SDMA boundary bugs, tightens `gm_sdma_blit` depth/stencil and pitched-copy guards, and stabilizes GitHub CI.

### Upgrade notes
- **Upgrading from `0.3.0b1`**: `'GRNT'` user-kernel ABI remains `2.2` and `libgarnet_m2vrt.dylib` remains ABI v2. BootKC users should update OpenCore `EFI/OC/Kexts/` alongside the app/bundle payload and reboot.
- **Issue #22 workaround**: Users who added `garnet-ip-dispatch=0` on `0.3.0b1` can remove it after upgrading to `0.3.0b2`.

### Fixed and improved since `0.3.0b1`
- **Multi-SKU VBIOS-reserved VRAM attach fix (Issue #22)**: Allow bounded `512 MiB` VBIOS reservation slack strictly below `minVramGiB * 1 GiB` in `sku_vram_plausible()` while preserving the exact `maxVramGiB * 1 GiB` ceiling, fixing `ip-dispatch: invalid-vram-geometry` on RX 9070 GRE (`12224 MiB`), RX 9070 / XT, AI PRO R9700, RX 9060, and 8 GB RX 9060 XT. Aligned RX 9070 GRE (`0x7550 rev 0xC2`) `displayMallChans` from `16` to `8` to match `dcn_odm_mst_pure.h`. (a903ba62)
- **GPU HUNG S5 warm-restart hardening**: On a latched `GPU declared HUNG` warm restart, `GarnetDriver::systemWillShutdown()` skips blocking ring waits, HDCP TA unload (retaining shmem), and HDR10 exit MMIO, performs immediate best-effort halts, and issues a bounded `smu_mode1_reset()` with PCI/ReBAR restore and `cold_post_wait_early_ready()` before PCIe quiesce (`garnet-s5-hung-reset=0` kill-switch, default ON). (865ffdca, b9f2fd77)
- **Navi 48 and single-SDMA boundary fixes**: Gate `sdma_ext_queue_quiesce()` on `sdma_active_instance_count(dev)` so single-SDMA Navi 44 never touches absent `SDMA1` MMIO, derive `gmc_vram_alloc_init()` pool sizes from `gmc.real_vram_size` so `hiPool` is never silently disabled, and add multi-SKU offline tests covering RX 9070 XT, RX 9070, RX 9070 GRE, AI PRO R9700/S/R9600D, and RX 9060 XT 8 GB / 16 GB. (58ebf982)
- **Metal `gm_sdma_blit` DCC depth/stencil and pitched-copy guards**: Enforce `gm_sdma_vk_fmt_is_depth_stencil()` and `img_has_dcc` (plus defense-in-depth refusal in `gm_sdma_blit_record_buf_tex()`) so depth/stencil and DCC depth/stencil surfaces never route through async SDMA/CP DMA, and reject non-3D `depth > 1`, non-divisible `bytes_per_row`/`bytes_per_image`, and 32-bit stride/origin overflows. (58ebf982)
- **Build and CI fixes**: Pin Khronos `Vulkan-Headers` to `v1.4.335` across CI workflows (providing `VK_EXT_present_timing` for `garnet-afmf`), define `_XOPEN_SOURCE 700` for strict C99 `realpath()` in `garnet_gl_denylist.c`, fix `EarlyReadyResult::elapsedMs`, and include `radv_darwin_export_gfx3d_pm4_v1` / `radv_darwin_export_surface_pm4_v1` in `radv-guard-test.sh`. (b9f2fd77, e92470f4, 8146440c)

## [0.3.0b1] - 2026-12-18

First beta of the `0.3.0` architecture series for RDNA 4 GPUs on macOS 26 (`main` branch). Compared against `0.2.8b2` (`stable`), `0.3.0b1` includes all `0.2.8b1` and `0.2.8b2` fixes (HDR10 SDR reference white, locked-HDR brightness slider bridging, Safari/`WebKit.GPU` sandboxing, high-TOLUD `<4 GiB` EFI RAM validation, and Electron/Chromium standin `IOSurface` stability) and adds the unified `libgarnet_m2vrt.dylib` ABI v2 Metal runtime, rebased Mesa 27 and `metal2vulkan`, GFX12 WMMA/FP8 acceleration, whitelist Zink OpenGL 4.6, built-in FSR 3.1.6 MetalFX, `'GRNT'` ABI `2.2` kernel hardening, and the `GarnetRX` brand and 3D app icon refresh.

### Upgrade notes
- **Required OpenCore EFI kext update**: `0.3.0b1` bumps the user-kernel ABI to `'GRNT'` `2.2` and replaces `libgarnetxlate.dylib` with `libgarnet_m2vrt.dylib` ABI v2. BootKC users upgrading from `0.2.8b2` or any earlier `0.2.x` release must update `EFI/OC/Kexts/` before rebooting (`Garnet.app` prompts with a one-click OpenCore EFI update). If you reboot with `0.2.x` kexts, Garnet falls back to software graphics instead of hanging on a black screen.
- **Full SIP users**: Unlock filesystem protection in `Garnet.app` (or run `garnetctl sip unlock-fs`), reboot, install `0.3.0b1` and update OpenCore EFI, then reboot again; you can re-lock Full SIP (`0x00000000`) afterward.
- **macOS Software Updates**: Disable Garnet (`garnet=0`) or uninstall it before installing any macOS update. Full-BAR users should switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if an update breaks Full-BAR booting).

### Added since `0.2.8b2`
- **Unified `libgarnet_m2vrt.dylib` ABI v2 Metal runtime**: Replaced the legacy `libgarnetxlate.dylib` ABI v4/v5 translation glue and 8-region compute grid decomposition with `libgarnet_m2vrt.dylib` (`GM2VRT_ABI_VERSION == 2`), adding per-command-buffer resource hazard tracking (`gm_hazard`, `GARNET_HAZARD_TRACK=0` disables), multi-threaded background metallib pre-translation (`gm_pretranslate`, `GARNET_PRETRANSLATE=0` disables), and an async transfer queue path. (93481462, 4176bafe, 2a3e9539, 40f4febf)
- **Rebased Mesa RADV Darwin (`5df509ae`) and `metal2vulkan` (`669c17169`)**: Updated both pinned external runtimes, bringing upstream GFX12 HiZ/PS epilogs, ACO strict-aliasing and `AMDGPU_VA_OP_UNMAP` fixes, unified `ac_nir_meta_cs_blit`, five Zink PSO disk-cache and barrier stutter fixes, RADV `STACK_ARRAY` / 256 KiB initial GFX IB reductions, and a `>128`-thread GFX12 WGP L0 coherency fix for workgroup barriers (`require_vulkan`). (51e90d23)
- **Opt-in direct GFX12 PM4 fast path (`GARNET_NATIVE_PM4=1`)**: Added direct GFX12 PM4 command builders for compute (with RADV-parity L2-preserving barriers and Set-0 reuse), blit (`GARNET_NATIVE_PM4_BLIT=0` disables), and standard VS+FS 3D draw encoders. On RX 9060 XT, `GARNET_NATIVE_PM4=1` lifts `garnet_perf_bench` blit throughput `1.89x` (`325.79` vs `172.32 GB/s`) and cold compile speed `2.4x` (`3.58` vs `8.57 ms`) while matching RADV compute and 10,000-draw throughput. (3329b3f2, 533f397a, 5b5d105e, ab22d074)
- **Higher-throughput Apple MLX WMMA and native GFX12 FP8 WMMA**: Upgraded Metal 3 GFX12 WMMA matrix recognition and MLX 0.32+ kernel matching (including `ZERO_ADDRESS` handling and `GARNET_MLX_WMMA=0` kill-switch), lifting RX 9060 XT `20x 4096^3` throughput from `~38 TFLOP/s` in `0.2.x` to `70.47 TFLOP/s` BF16 and `53.66 TFLOP/s` FP16; live-verified native GFX12 FP8 cooperative-matrix GEMM (`E4M3` and `E5M2`, `max_abs_err = 0`) alongside Metal 4 `matmul2d` WMMA (`FP16 57.03 TFLOP/s`, `BF16 57.52 TFLOP/s`, `UINT8 110.09 TOPS`). (72dbdca9, 87cc492a, 2fcabf98, 6b861ba2)
- **Built-in MetalFX FSR 3.1.6 and ray-regeneration extensions**: Wired AMD FidelityFX FSR 3.1.6 upscaling (`0.332 ms`) and frame generation (`0.676 ms`) with spatial/temporal denoising into `GarnetMetal.bundle` and `garnet-fx`, plus additive FX capability hooks and ray-regeneration extensions. (24937be6)
- **Whitelist Full-SIP Zink OpenGL 4.6 (`GarnetZinkGLDriver.bundle`)**: Added live-verified OpenGL 4.6 / GLES 3.2 support over RADV using a whitelist-first routing policy (built-in Minecraft and Blender entries, configurable in `Garnet.app` and `garnetctl opengl mode|allow`; non-whitelisted apps stay on `AppleMetalOpenGLRenderer`). (8fac6514, 6b861ba2)
- **Per-app FPS cap pacing and Game Mode scheduling priority**: Added per-application frame-rate cap and `GARNET_GAME_MODE` scheduling controls in `Garnet.app` and `garnetctl app-profile`. (d225516b, 8fac6514)
- **Kernel `'GRNT'` ABI `2.2` hardening and dynamic GTT scaling**:
  - Per-session 4 KiB read-only shared timeline counter page (`RDNA4N_MEM_TIMELINE_RO_PAGE`, `0x80000004`) so `MTLSharedEvent` / `RDNA4EventTimelineBox` reads completed values in userspace via atomic load, eliminating hot-path `selector 48` ioctls and `WebKit.GPU` Seatbelt audit spam. (005ec0b5, 556c5be6)
  - Dynamic global GTT ceiling scaled from physical memory (`max(512 MiB, round_up_1GiB(RAM / 3))`, replacing the fixed `8 GiB` cap while preserving the `256 MiB` writable `host_import` reserve). (005ec0b5)
  - Host-RAM GPUVM page-table shadow (`garnet-pt-shadow=0` disables), confirmed `0xFFFFFFFF` PCIe link-loss fail-closed guard, deterministic `IOBSD` matching notification for BootKC deferred VFS initialization, O(1) VRAM placement slab / `<4 GiB` low-VA allocator, and IP-block dispatch tables. (e13093fa, 931033ec, 005ec0b5)
  - Unified submit-boundary `gm_bytes_ring` flush on emergency Full-BAR BAR0 overflow (replacing per-call PCIe write-combined readbacks). (556c5be6)
- **Multi-stream DML 2.1 FAMS2 v2.1 and RunPM hardening**: Lifted the single-display `disp2Active` disarm gate so up to 4 active displays can run DML 2.1 FAMS2 v2.1 with strict SW+HW FAMS2/VRR mutual exclusion, and hardened opt-in `garnet-runpm=1` wake/BACO invariants (`garnet-runpm=1` remains off by default). (697fe34b)
- **PSP 14.0.x ASD and DCN 4.01 HDCP 1.4/2.3 controller foundation**: Added PSP `TaFwType::Asd` loading with 0-based TA session IDs (live-verified on Navi 44 PSP `14.0.2`: `Garnet,PspAsdLoaded = Yes`, `Garnet,PspAsdSessionId = 0`), DCN 4.01 DP AUX / HDMI I2C HDCP 1.4/2.3 hardware controller wiring, and `garnet-hdcp=0` kill-switch (physical monitor HDCP encryption remains unverified). (240fd1bb, 1b690f71, 23a2e31f, 2fcabf98)
- **`Garnet.app` and `garnetctl` workflow upgrades**: Added the guided 3-step reboot-verified Pure BootKC migrator (`garnetctl migrate-bootkc`), dual-channel (`stable` / `cutting-edge`) release and HTTPS update manager targeting `InSnh-Gd/GarnetRX`, and persistent multi-GPU fan curve / Zero-RPM / PPT restoration via a root LaunchDaemon (`com.garnet.fan-profile.plist`). (7b6417bd)
- **Internal `garnet-framepath` CLI profiler, CI KPI verifier, and QEMU RDNA 4 harness**: Added the standalone `tools/rdna4/native/garnet-framepath.cpp` frame-path latency CLI (consuming `'GRNT'` trace ring hooks), static Mach-O `MH_KEXT_BUNDLE` KPI/relocation verification (`tools/ci/verify-kext-kpi.py`), Meson macOS/ASan test parity, and the QEMU PCIe RDNA 4 emulator harness (`tools/emu/qemu/`). (08f534e0, 3cf5ed5f, f0ea365c, 8d7e543b)
- **`GarnetRX` branding and 3D `Garnet.app` icon**: Added light/dark `GarnetRX` brand assets, `1280x640` Social Preview, and an 8-size macOS HIG-aligned 3D `AppIcon.icns` embedded in `Garnet.app`; updated repository, release, and update URLs to `InSnh-Gd/GarnetRX` while keeping all internal `Garnet` kext, bundle, CLI, and boot-arg names unchanged.

### Changed and fixed since `0.2.8b2`
- **Cross-usage `IOSurface` DCC and `NoCopy` hardening**: Extended `0.2.8b2`'s Issue #21 fixes with usage-scoped `ioaccel_vram` negative caching and stricter locked `IOSurfaceLock` `NoCopy` bounds validation. (bf507933)
- **Retired legacy fallbacks**: Removed the retired `libgarnetxlate.dylib` shim layer, legacy 8-region compute grid decomposition, and unused sideband copy-out fallbacks in the unconditional zero-copy display pipeline. (41b2c065, 93481462, 47bab321)
- **Version SSOT and three-branch split**: Promoted `main` to `0.3.0b1` (`channel=beta`, `kext=0.3.0b1`, `build=30000`, `'GRNT'` ABI `2.2`), kept `0.2.x` maintenance on `stable`, and moved the direct native `AIR -> NIR -> ACO -> PM4` (`NativeMetal-AMD`) work to `cutting-edge` (`0.3.0-alpha`).

## [0.2.8b2] - 2026-12-18

Pre-release `0.2.8b2` for RDNA 4 GPUs on macOS 26. This beta builds on `0.2.8b1` with kernel DMA/IOSurface and Metal standin-texture fixes for Issue #21.

### Fixes
- Fixed `<4 GiB` DMA and host-import rejections on systems with `TOLUD > 2.5 GiB` (`ramtop_pure.h` / `garnet_dma_mapper.cpp`): DMA validation now trusts UEFI `EfiConventionalMemory` ranges below 4 GiB and hard-refuses only fixed platform MMIO `[0xFEC00000..0x100000000)`, `EfiMemoryMappedIO` overlaps, and dynamic PCI BAR ranges, with rate-limited refusal logs across DMA mapping and `IOAccelResource2` / host-import paths. (83964c44)
- Fixed single-plane `IOSurface` shared-VRAM imports with trailing page padding being misclassified as multi-plane surfaces (`garnet_ioaccel_res_pure.h` / `garnet_ioaccel_res.cpp`). (83964c44)
- Fixed standin `IOSurface` `bytesNoCopy` lock ordering and GFX12 DCC parity in `GarnetMetal`: plane offsets are now computed strictly from locked `IOSurfaceLock` base addresses before reading `pbase`, and `MTLTextureUsagePixelFormatView` textures chain `VkImageFormatListCreateInfo` so RADV keeps Inline DCC enabled. (870e9029)
- Fixed standin `IOSurface` readback stalls and redundant copies in `GarnetMetal`: standin writeback staging now uses `GM_SHARED_VRAM_GTT_ONLY` (preventing silent write-combined BAR0 VRAM spill, with a `MOVNTDQA` streaming-load fallback for emergency WC reads), superseded async writebacks coalesce before publish, `MTLStoreActionDontCare` attachments skip unnecessary writeback tracking, and read-only `Managed` `NoCopy` buffers can spill to Full-BAR VRAM on GTT OOM while staying cached GTT first. (870e9029)

## [0.2.8b1] - 2026-12-18

Pre-release `0.2.8b1` for RDNA 4 GPUs on macOS 26. This beta builds on `0.2.7` with configurable HDR10 SDR reference white and locked-HDR brightness slider bridging, plus fixes for Safari/`WebKit.GPU` sandboxing, multi-process GTT exhaustion, and an early BootKC kernel panic on macOS 26.7.3.

### New features
- Configurable HDR10 SDR reference white (`80` to `1000` nits; `0`/unset keeps the default `203` nits hardware bypass) across primary, secondary, and 2:1 ODM pipes using a PQ-domain soft-shoulder LUT in `MPCC_OGAM` so SDR desktop content is no longer stuck dim on external HDR10 monitors. Configure live per display or via boot arguments (`garnet-hdr-refwhite=<80..1000>`) in `Garnet.app` Display Options or `garnetctl display-options --hdr-refwhite`. (18460f35, a3322de3, a1447c37)
- Locked-HDR macOS brightness slider bridging: on HDR10 monitors whose OSD and DDC/CI brightness lock in HDR mode, moving the macOS brightness slider adjusts HDR10 SDR reference white live (`80` to `min(peak, 600)` nits) while keeping physical SDR DDC brightness isolated across HDR10 switches (`garnet-hdr-slider=0` disables, `1`/unset = auto on locked HDR monitors, `2` = force in HDR10 via `Garnet.app` or `garnetctl display-options --hdr-slider off|auto|force`). (18460f35, a3322de3)

### Fixes
- Fixed `com.apple.WebKit.GPU` (Safari) being misclassified as Small-BAR with stale `128 MiB`/`256 MiB` memory caps when macOS 26 Seatbelt denies IORegistry `iokit-get-properties` reads. Sandboxed Metal clients now derive Full-BAR policy and memory caps from Seatbelt-free Vulkan device properties (`>= 90%` visible VRAM threshold) without triggering `deny(1)` traps. (f0bceec0)
- Fixed multi-process GTT exhaustion and `WebKit.GPU` / `WindowServer` crashes (`GlyphCache` `SIGSEGV`, `create_pipeline_state` `SIGABRT`, nil client-storage textures, and `0x0` UTCL2 faults): raised the global GTT cap ceiling from `4 GiB` to `8 GiB` with a `256 MiB` reserve for writable host-memory imports, capped per-process non-VRAM GTT recycling at `128 MiB`, added synchronous staging/ring eviction and transient Full-BAR BAR0 spill (never retained in `free_list` after completion) on GTT OOM, made inline argument/bytes OOM fail closed, and added monotonic timeline-value caching to skip redundant `TIMELINE_QUERY` userclient calls. (f0bceec0)
- Fixed an early (~0.75 s) BootKC kernel panic (`Taking non-sleepable RW lock with preemption enabled`) on macOS 26.7.3 caused by calling `vnode_open()` before `bsd_init()` mounts the root filesystem; all BootKC VFS paths now gate on `IOBSD` + `vfs_rootvnode()` and defer cleanly until root VFS is mounted. (f0bceec0)

## [0.2.7] - 2026-12-18

Stable `0.2.7` release for RDNA 4 GPUs on macOS 26. This release builds on `0.2.7b1` and `0.2.7b2` (including every user-visible change since `0.2.5`), turns runtime GFXOFF on by default, and adds boot handoff, display, Metal, video, and sensor fixes.

### Upgrade notes
- BootKC users upgrading from `0.2.5`, a `0.2.6` beta, `0.2.7b1`, or `0.2.7b2` must update OpenCore EFI before rebooting. This release needs matching `0.2.7` kexts in `EFI/OC/Kexts/`. `Garnet.app` reminds you after installation and offers a one-click OpenCore EFI update. If you reboot with an older kext anyway, Garnet falls back to software graphics instead of a black screen with only a cursor.
- Full SIP users need to unlock filesystem protection in `Garnet.app` (or run `garnetctl sip unlock-fs`), reboot, install the update and update OpenCore EFI, then reboot again. You can re-lock Full SIP afterward.
- Disable Garnet (`garnet=0`) or uninstall it before installing a macOS update. If you use Full-BAR, switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if a macOS update breaks Full-BAR booting).

### Changes since 0.2.7b2
- Runtime GPU idle power gating (GFXOFF) is now on by default, with 1,000 ms idle hysteresis and sleep/wake safeguards. If your system hits wake issues, turn off Idle GPU Sleep in `Garnet.app` or add `garnet-gfxoff=0` to boot arguments. (6e8be13f)
- Display clocks (`DISPCLK` and `DPPCLK`) now track per-pipe minimum floors and step down safely when display demand drops (`garnet-dispclk-lower=0` disables lowering). Dual-display DPMS also unpins memory clocks (`UCLK`) once the secondary display finishes blanking. (cfa6652d, 398d926d)
- Boot handoff to the desktop now publishes `AAPL,boot-display`, clears the console framebuffer with a write barrier, and coalesces WindowServer display updates during transitions (`WSAA Defer`). This keeps the Apple boot logo, progress bar colors, and cursor handoff clean without duplicate DisplayPort HDR10 syncs or multi-second blanking on same-timing SDR/HDR10 switches, and adds bounded lease retries plus a lock-free transition watchdog so secondary displays come up cleanly. (56cf4022, d7cde941, b07e2d0a, 522ec2b6, afcb9f8f)
- DisplayPipe tiled scanout (`SW_64KB_2D`) now applies matching 4-BPP (SDR/10-bit) and 8-BPP (FP16 HDR10) DML 2.1 snapshots on depth flips. This release also fixes washed-out HDR10 (`RGhA`) output from double-PQ encoding and sends an explicit SDR (`EOTF=0`) InfoFrame on DisplayPort when exiting HDR10. (00355bf9, 55c0edb7)
- Fixed DCN 4.01 color-management and output-format edge cases across displays: odd horizontal timings (`OTG_H_TIMING_DIV_MODE_MANUAL`), 6-bpc links, DVI-TMDS detection, HDMI YCbCr 4:2:0 random dithering and unplug state resets, 2:1 ODM partner-pipe rollback, color-matrix register setup, and deferred SDR gamma/CLUT updates during HDR10 and display switches. (48d078ca, 305d5b7e, c0d14efa, b07e2d0a)
- Rotating a primary display 90, 180, or 270 degrees no longer hides the pointer (macOS falls back to its rotated software cursor cleanly across sleep and wake), and the display mode table cap increased from 512 to 1,024 so high-refresh HiDPI, HDR, and rotated mode lists are not truncated. (7ed2b30f)
- Periodic software VBL fallback now schedules against absolute Mach deadlines to avoid timing drift, and multi-VMID MES TLB invalidation combines flushes into one hardware request. (a5b91e34, 836fcce3)
- Metal updates: implemented `-[MTLTexture newTextureViewWithDescriptor:]`, fixed `Depth32Float_Stencil8` and `X32_Stencil8` copy byte sizing with 4-byte-aligned temporary scratch copies for unaligned depth/stencil uploads and readbacks, and closed a `waitUntilScheduled` synchronization edge case on non-`ioaccel_vram` (`host_import` and Small-BAR) IOSurface writes. (6d3c20ba, 6a4001cf, 7124b863)
- Hardware video fixes: added H.264 dynamic IDR resolution resize and in-band SPS/PPS updates in VideoToolbox (`libgarnetvt.dylib`), and added AppleGVA HEVC Main Still Picture, SPS/PPS scaling lists, and SPS long-term reference picture support so macOS 26 HEIC wallpapers and still images decode without black thumbnails. (22b80fac, 6588cef9, 9ca838a6)
- `SMCGarnetGPU.kext` now exposes lowercase per-GPU temperature aliases (`TG{i}d`, `TG{i}p`) alongside uppercase `TG{i}D`/`TG{i}P` and maps `TG1d` to GPU 0 VRAM temperature on single-GPU setups for iStat Menus compatibility. (8b20f294)
- Updated `README.md`, `README.zh-CN.md`, and architecture docs to cover default-on GFX12 Inline DCC VRAM compression (`garnet-dcc=0`, `garnet-dcc-scanout=0`) and clarify that macOS `AppleVTD` drives Intel VT-d (`DMAR`) only (AMD hosts run verified physical passthrough over the 1 GiB `VMID 0` GART, while bare-metal Intel VT-d remains untested). (fcacb263, 5f8a2d0d)

### Highlights in 0.2.7 (since 0.2.5)
- ACPI S3 deep sleep and wake are on by default (`garnet-s3=0` or `Garnet.app` disables them), with SDMA7 VRAM save/restore and post-D3cold display recovery.
- DisplayPort 2.0/2.1 (UHBR), default-on HDMI 2.1 (FRL with DSC), passive DisplayPort-to-HDMI (DP++) adapters, and HDMI TMDS YCbCr 4:2:0 output with automatic link-rate or TMDS fallback, supporting up to 4K at 160 Hz with HDR10.
- Zero-copy tiled VRAM display pipeline (`GarnetDisplayPipe`) with default-on GFX12 Inline DCC VRAM compression, hardware cursors on primary and secondary displays, System Settings and `garnetctl display-rotate` rotation, FreeSync VRR (standby until enabled in System Settings), DDC/CI brightness on primary and secondary displays, and standalone `GarnetHDAU.kext` display audio.
- 5-point custom fan curve, Zero-RPM temperature and hysteresis, GPU power limit (PPT) offset (including `-30%` minimum on macOS 26), Activity Monitor GPU usage stats, and optional `SMCGarnetGPU.kext` VirtualSMC telemetry (Stats, iStat Menus) that leaves fan keys to `SMCSuperIO` when present.
- Apple MLX FP16 and BF16 matrix math on RDNA 4 matrix units (about 7x to 10x faster than scalar shaders, up to about 38 TFLOP/s on an RX 9060 XT 16 GB, reporting `amdgpu_gfx12`), Full-BAR immediate Metal buffer placement in VRAM, and updated bundled Mesa RADV and `metal2vulkan` builds.
- Unified Vulkan Video hardware decode/encode backend across VideoToolbox, AppleGVA, and MediaExtension with direct GPU frame writeback, fixes for H.264/HEVC VBR, dynamic resolution changes, alpha-channel video, and AV1 film grain, and non-interference with Wine/CrossOver.
- Expanded 1 GiB `VMID 0` GART and persistent `IODMACommand::kMapped` DMA mappings (physical passthrough verified on AMD AM5; bare-metal Intel VT-d compatibility untested).
- Radeon RX 9070 (16 GB), RX 9070 GRE (12 GB), and RX 9060 XT (8 GB) are now supported instead of experimental alongside RX 9060 XT (16 GB) and RX 9070 XT (16 GB).
- Redesigned `Garnet.app` with plain-language tabs and post-install guidance, BootKC kext-mismatch fallback to software graphics, `GarnetRecover.efi` option `[4]` Small-BAR boot fallback, quarantine-free installs, and privacy-scrubbed diagnostics export capped at 200 MiB.

### Known issues
- Runtime power management (`garnet-runpm=1`) stays off by default. Runtime GFXOFF (`garnet-gfxoff=0` disables) and ACPI S3 deep sleep (`garnet-s3=0` disables) are on by default.
- Systems with an unclaimed integrated GPU enabled in BIOS can wait about 90 seconds before entering sleep. Disable the unused iGPU in BIOS or load a driver for it to avoid the delay.
- Hardware IOMMU (`AppleVTD`): macOS drives Intel VT-d (`DMAR`) only and has no native AMD-Vi (`IVRS`) driver. AMD hosts run verified physical passthrough over the 1 GiB `VMID 0` GART (`Garnet,IommuStatus = "off-no-iommu"`); bare-metal Intel VT-d (`DisableIoMapper = false`) has not been tested on real hardware yet.
- Passive DisplayPort-to-HDMI (DP++) adapters and HDMI TMDS YCbCr 4:2:0 modes have not been verified on physical displays yet.
- Radeon RX 9060 and Radeon AI PRO R9700 / R9700S are still experimental and untested on real hardware. Radeon AI PRO R9600D is still blocked.

## [0.2.7b2] - 2026-12-17

### Changed
- Enabled ACPI S3 deep sleep and wake by default (`garnet-s3=0` kill-switch) with faster VRAM save/restore and post-D3cold display recovery. (d79750a9, 056b67cc, ea61f90a, a9a8888b, 15bf3944, af37b363)
- Added passive DisplayPort-to-HDMI (DP++) and HDMI YCbCr 4:2:0 support, exposed display rotation in macOS System Settings and `garnetctl display-rotate`, and graduated Radeon RX 9070 (16 GB) out of experimental. (8620cdde, a4b57752, 86f5dcb5, d9fe9e6f, 02c43254)
- Fixed dual-monitor 4K 160 Hz HDMI 2.1 drag stutter and glitches, rapid primary DisplayPort rotation failures, desktop sync-timeout freezes, Finder/Dock unplug deadlocks, and concurrent graphics resource teardown panics; upgraded diagnostics export with tail-retained logs, crash/hang digests, sleep/power context, and a 200 MiB archive cap. (cbe90daa, 087d40d0, be3cfbfd, c3a348de, 8c2841da, 189c00d7)

## [0.2.7b1] - 2026-12-17

This section covers every user-visible change since `0.2.5`. The `0.2.6` betas were never published as a stable release, so their changes are included here.

### Upgrade notes
- BootKC users upgrading from `0.2.5` or a `0.2.6` beta must update OpenCore EFI before rebooting. This release needs matching `0.2.7b1` kexts in `EFI/OC/Kexts/`. `Garnet.app` reminds you after installation and offers a one-click OpenCore EFI update.
- Full SIP users need to unlock filesystem protection in `Garnet.app` (or run `garnetctl sip unlock-fs`), reboot, install the update and update OpenCore EFI, then reboot again. You can re-lock Full SIP afterward.
- Disable Garnet (`garnet=0`) or uninstall it before installing a macOS update. If you use Full-BAR, switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if a macOS update breaks Full-BAR booting).

### Added
- DisplayPort 2.0/2.1 (UHBR) and HDMI 2.1 (FRL with DSC) output, which enables high refresh 4K modes such as 4K at 160 Hz with HDR10. Garnet drops to a lower link rate automatically when a cable or display cannot hold full speed. (a60d7495, 93f3df08, 13bb0b09, 45e85da2, e7e76782)
- Secondary displays now get a hardware cursor, which fixes choppy pointer movement and high WindowServer CPU use. They also support DDC/CI brightness, DisplayPort and HDMI audio, HDR10, variable refresh rate, and rotation. (a1b23916, b09cc46b, 47e7ec0e, 57847061)
- Display rotation (90, 180, and 270 degrees) and macOS variable refresh rate (FreeSync) on primary and secondary displays. VRR stays in standby until you turn it on in macOS, so idle power stays low. (728bc54c, 57847061)
- Fan and power controls in `Garnet.app` and `garnetctl`: a 5-point custom fan curve, Zero-RPM temperature and hysteresis settings, and a GPU power limit offset. (992471c9, c53509f7)
- `SMCGarnetGPU.kext` reports GPU temperatures, board and rail power, core voltage, and fan speeds through VirtualSMC, so monitoring apps such as Stats and iStat Menus can show them. When `SMCSuperIO` or another fan plugin is installed, it leaves fan readings to that plugin to avoid a boot panic. OpenCore Assistant installs and enables it when `Lilu.kext` and `VirtualSMC.kext` 1.3.8 or newer are present. (e0f11f2e, 358a8abb, 269daccd)
- Apple MLX FP16 and BF16 matrix math now runs on the RDNA 4 matrix units under Metal 3. In our tests this was about 7x to 10x faster than scalar shaders, reaching about 38 TFLOP/s on an RX 9060 XT 16 GB. MLX now reports the GPU architecture as `amdgpu_gfx12` instead of `Unknown`. (6efd17ae, a20bf540)
- Exported diagnostics from `Garnet.app` have usernames, hostnames, hardware IDs, and private IP addresses removed automatically. (ef128fbf, b8d9eafd)
- `GarnetRecover.efi` has a new option `[4]` that switches OpenCore to Small-BAR from the boot menu, for when a macOS update breaks Full-BAR patching. (fe143052)
- Persistent `IODMACommand::kMapped` DMA mappings and an expanded 1 GiB `VMID 0` GART (`32 x 16 MiB` paging slots, lazy TLB invalidation, 256-entry LRU mapping cache, hang quarantine, and S3 teardown) for AppleVTD (Intel VT-d) compatibility. Because macOS has no native AMD-Vi (`IVRS`) driver, AMD AM5 testing verified the physical-passthrough + 1 GiB GART path (`Garnet,IommuStatus = "off-no-iommu"`); bare-metal Intel VT-d (`DisableIoMapper = false`) has not been tested yet. (7c5765e6, d0b857c8, dd4be832)
- GPU usage statistics are now reported to Activity Monitor. (3ced94ac)
- Radeon RX 9070 GRE and RX 9060 XT 8 GB are now supported instead of experimental. (ff1ee26b)

### Changed
- `Garnet.app` has a simpler layout with plain-language guidance on the Install, OpenCore, Status, App Tuning, Vulkan, and MetalFX tabs, and prompts you with next steps after installation. (7a4c818e)
- The desktop now uses a single zero-copy display pipeline that can show tiled and compressed VRAM directly on one or two monitors. (64e93c02, 6019ec65, 85ba5ae7, f38de368, 2472e3ae)
- HDMI 2.1 FRL output is on by default (it was off in `0.2.5`). If negotiation fails, Garnet falls back to a lower rate or to TMDS. (13bb0b09, 269daccd)
- DisplayPort and HDMI audio moved into its own kext, `GarnetHDAU.kext`. (1064f6f1)
- Hardware video decoding for VideoToolbox, AppleGVA, and MediaExtension now uses one Vulkan Video backend, and the GPU writes decoded frames back without CPU copies. (1b8c4209, a11f355a)
- On Full-BAR systems, managed Metal buffers move to VRAM right away for faster compute. Small-BAR systems still move them on demand. (baf78041)
- Runtime GPU power saving received stability fixes. It is still off by default and can be turned on in `Garnet.app`. Display power saving stays on by default; an RX 9060 XT idled at about 26 to 29 W in testing. (6e3082d5, d2e7e75c)
- OpenCore Assistant removes retired pre-Garnet kexts from `EFI/OC/Kexts/` and from recovery backups, and drops obsolete boot arguments. Switching between AuxKC and BootKC removes leftover Garnet kexts and leaves third-party kexts alone. (269daccd, fe143052)
- Updated the bundled Mesa RADV and `metal2vulkan` builds. (65cbcf08, dbefa598, 6efd17ae)

### Fixed
- Upgrading a BootKC install without updating OpenCore EFI first no longer boots to a black screen with only a cursor. If an older kext is still loaded, Garnet falls back to software graphics so the desktop stays visible. (9ab2db1b, 7a4c818e)
- HDR10 on DisplayPort no longer looks overexposed or clips brightness at unscaled resolutions such as 1080p, 1440p, and native 4K. Washed-out HDR10 colors are fixed, and new dithering removes visible banding in 10-bit gradients. (ad68081e, 2a49f7f4)
- HDMI monitors keep their own color profile instead of falling back to Rec. 2020. (a1b23916)
- Fixed black screens on cold boot, hangs when plugging in a display, and freezes or flicker during mode switches and brightness changes. (7177a5ac, 7f661cb7, ad68081e)
- The brightness slider stays in sync with DDC monitors, secondary display audio keeps working after a mode change, and HDR10 no longer stays active after you unplug an HDR display. (27250660, 4b6ce268, ad68081e)
- Fixed a hang during early boot when `SMCGarnetGPU.kext` loaded alongside Lilu and other VirtualSMC plugins. (6a78efe5)
- The boot watchdog no longer misreads slow boots from slower drives or FileVault volumes as failures. Machines with emulated NVRAM get a disk-based watchdog fallback. (a43b4e83, 9437af0a, 278747f7)
- Fixed a kernel panic during display mode switches. (824cca66)
- Fixed memory allocation errors (`0xe00002be`) on GPUs with more than 4 GiB of VRAM and in AuxKC installs. (1da3af80, b10f3daf)
- Fixed corruption while live-resizing windows and visual artifacts from reused graphics memory. (47d6c187, 5e468522)
- Fixed Metal and OpenGL rendering and stability bugs, including missing screen clears, corrupted frames in apps that draw into an image they also read, stalls while compiling shaders for some compute workloads, shader cache permission errors in sandboxed apps such as Safari, and broken desktop widget rendering. (077efa8b, e72d1db7, 1e656ff9, 5ea76122, b9fafc8d)
- Fixed hardware video export problems in video editors with H.264 and HEVC variable bitrate, HEVC streams that change resolution partway through, video with an alpha channel, and AV1 film grain. (3f3c10b9, 98e85cd3)
- Garnet's video acceleration no longer interferes with Wine and CrossOver apps. (7c31d78a)
- `Garnet.app` now shows negative GPU power limit minimums correctly on macOS 26 instead of `0%`. (269daccd)
- Kexts (including BootKC builds), bundles, tools, and `GarnetRecover.efi` install without macOS quarantine flags. (05b46a9a, 269daccd, 841a9a3d)

### Known issues
- HDMI 2.1 at 4K 160 Hz can still stutter or tear while you drag windows, and switching into 4K 160 Hz at runtime can briefly glitch the display. Setups with two monitors are affected most, and DisplayPort handles this mode better. Fixes are planned for `0.2.7b2`.
- Rotating the primary DisplayPort monitor through several angles in quick succession can fail a mode switch and require a reboot. Rotating a secondary display works.
- Runtime GPU power saving and ACPI S3 deep sleep are off by default. macOS idle sleep prevention stays on by default.
- Passive DisplayPort-to-HDMI (DP++) adapters and HDMI YCbCr 4:2:0 modes are not supported yet. Both are planned for `0.2.7b2`.
- Radeon RX 9060, RX 9070, and Radeon AI PRO R9700 / R9700S are still experimental and have not been tested on real hardware. Radeon AI PRO R9600D is still blocked.

## [0.2.5] - Pending hardware sign-off

### Changed
- Consolidated pre-`v0.2.6` stability, boot watchdog, display pipe hook, MES/VMID/GFXOFF hardening, and Metal timeline sync fixes on `main`.

## [0.2.0] - 2026-11-30

### Added
- Standalone `Garnet.kext`, `GarnetAccel.kext` (direct-PCI `GarnetAccelerator` with `GarnetMetalOps` ABI 4+ and pure-IOKit boot sequencing), `GarnetPCIBarCompat.kext`, and `GarnetRecover.efi`.
- Default-ON zero-boot-arg desktop configuration, default-allow app policy with `app-denylist.txt`, and `garnetctl verify`.
- Metal 3 and Metal 4 acceleration via Rust `libgarnetxlate.dylib`, GFX12 WMMA `matmul2d`, multi-level ray tracing with motion blur, Raster Order Groups, and persistent shader/pipeline caching.
- Built-in AMD FidelityFX FSR 3.1.4/3.1.6 MetalFX backend and external FSR 4 provider interface.
- OpenGL 4.1 acceleration, calibrated `RLC_REFCLK` GPU timestamps, VCN 5.0 hardware video decode/encode (`libgarnetvt.dylib`, `GarnetVideoDecoder.appex`, optional `GarnetVADriver.bundle`).
- 10-bit SDR, 10/12-bit DSC, gated DisplayPort HDR10, experimental DP + HDMI dual display, idle-sleep safeguard, opt-in ACPI S3, and compact LZMA (`ULMO`) `.dmg` packaging with LGPL-3.0 Section 4 notices.

---

For detailed `v0.2.0` and earlier (`v0.1.2`, `v0.1.1`, pre-Garnet) historical release notes, see [CHANGES.md](CHANGES.md).
