# Video Decode, Video Encode, and Media Extensions

## 1. Standardize Userspace Hardware Video on RADV Vulkan Video (Retire Direct Native VCN 5.0 Bypass)

- **Status**: Accepted (Retired userspace native VCN 5.0 bypass)
- **Date**: 2026-12-09 (indexed in domain docs `2026-12-10`)
- **Primary Record**: [ADR-0001: Retire Userspace Direct Native VCN 5.0 and Standardize on Vulkan Video](../adr/0001-defer-vcn5-native-decode.md)
- **Repos**: `Garnet` (`src/garnet-vt/`, `src/garnet-va-gva/`, `src/garnet-media-ext/`, `src/garnet/src/amd/garnet_vcn_*`, `src/garnet/src/vcn/garnet_jpeg_v5.cpp`), `mesa` (`src/amd/vulkan/radv_video.c`)

### Summary
- All userspace hardware video decode and encode across VideoToolbox (`libgarnetvt.dylib`), AppleGVA (`GarnetVADriver.bundle`), and `MediaExtension` (`GarnetVideoDecoder.appex`) standardize exclusively on **RADV Vulkan Video** running over the kernel VCN0/VCN1 scheduler (`99.99 dB` PSNR at 4K60 across H.264, HEVC, and SVT-AV1).
- macOS's built-in `IOAccelVideoContext2` path targets older VCN2/3 hardware without AV1/VCN 5.0 support and is **not** adopted to replace RADV Vulkan Video.
- The kernel VCN 5.0 scheduler (`garnet_vcn_ring.cpp`, `garnet_vcn_device.cpp`) and hardware JPEG 5.0 engine (`garnet_vt_jpeg.*`, `garnet_jpeg_v5.cpp`) remain active.

## 2. Default H.264 VideoToolbox Encode Reordering to Flat 2-B (`maxB = 2`) Over 3-B Hierarchical Pyramid

- **Status**: Accepted
- **Date**: 2026-12-12
- **Repos**: `Garnet` (`src/garnet-vt/garnet_vt_encoder.c`, `src/garnet-vt/garnet_vt_reorder.c`, `src/garnet-vt/garnet_vt_h264_encode.c`)

### Context & Measured Evidence
- `garnet_vt_reorder` + `garnet_vt_h264_encode` implement full H.264 3-B hierarchical pyramid support (middle reference B-frame `B_ref`, explicit `RefPicList0` modification `RPLM L0`, `MMCO op=1` unmarking, and SPS VUI `bitstream_restriction_flag` / `max_num_reorder_frames`), verified at `minPSNR = 88.98 dB` across 32-frame scene-cut round-trips on both Apple software and Garnet VCN 5.0 hardware decoders.
- However, live testing with Adobe Premiere Pro 2026 (`VideoToolboxHwCodecHelper::OnEncodeCompletion` -> MainConcept `mc_mux_mp4` v14) showed that Premiere Pro strips `CMSampleBuffer` attachments (except `NotSync`), converts frames to raw Annex B, and lets `mc_mux_mp4` synthesize the ISO BMFF `sdtp` box itself. For H.264 3-B hierarchical pyramid streams (`I, P, B_ref, B1, B3`), `mc_mux_mp4` systematically writes `sdtp = 0x18` (`sample_is_depended_on = NO`) on every `B_ref` (`nal_ref_idc = 2`, which `B1`/`B3` depend on and which advances `frame_num`).
- During QuickTime Player scrubbing and `AVAssetImageGenerator` random-access seeks, `AVFoundation` honors `sdtp = 0x18` and skips `B_ref` before invoking VideoToolbox, producing visible macroblock corruption even on Apple's own software H.264 decoder (`PSNR = 30.76 dB`, `MSE = 54.59` on `B1`) and fail-closed `frame_num` discontinuity errors (`-12911` / `-11821`) on Garnet's hardware decoder.
- Probing Apple's own H.264 VideoToolbox encoder confirmed Apple itself never emits H.264 reference B-frames (`B_ref`), using flat non-reference B-frames (`reorder_depth = 1`) instead.

### Decision & Retirement Criteria
- Keep H.264 default `AllowFrameReordering` encoding at **flat 2-B** (`maxB = 2`, `I P B B`, `reorder_depth = 1`, `max_num_ref_frames = 2`, zero `B_ref`, zero `MMCO` needed), while retaining HEVC 3-B hierarchical pyramid (`maxB = 3`) and keeping the H.264 3-B pyramid + `RPLM L0` + `MMCO` implementation tested in `garnet_vt_reorder` / `garnet_vt_h264_encode`.
- Revisit enabling H.264 3-B pyramid by default only if NLE MP4 muxers (including MainConcept `mc_mux_mp4`) correctly preserve `sdtp` dependency flags for H.264 reference B-frames.

## 3. Adaptive `GarnetVT` Memory Placement, Process-Wide Import Budgeting, and Pre-Submit DPB Invalidation

- **Status**: Accepted
- **Date**: 2026-12-12
- **Repos**: `Garnet` (`src/garnet/src/amd/garnet_multisession_pure.h`, `src/garnet/src/amd/garnet_session_vm.cpp`, `src/garnet-vt/garnet_vt_{session,pipeline,import,nal,sample,vp9,av1_decode,engine,decoder}.*`, `src/garnet-media-ext/GarnetMediaExtDecoder.m`)

### Context & Root Cause
- High-bitrate 4K 10-bit HEVC dynamic wallpapers and multi-session VideoToolbox decode workloads could exhaust the global kernel system-memory pool (`gSysHeldBytes` cap) because:
  1. `n1c_query_info()` reported per-session GTT usage instead of global `gSysHeldBytes + gSysPendingBytes`, hiding cross-process GTT pressure from userspace budgets.
  2. `GarnetVT` placed decode bitstream buffers in GTT even on Full-BAR GPUs, destroyed existing ring buffers before allocating replacements during growth, and let per-device `garnet_vt_import` caches accumulate uncompressed surfaces across sessions without a process-wide cap or staging spill to visible VRAM.
  3. When a frame failed before VCN submission (for example, pixel-buffer allocation or IOSurface import failure under memory pressure), the decode frontends returned an error without invalidating the codec DPB. Subsequent inter frames then referenced un-decoded or stale DPB slots, producing horizontal CTU motion-compensation corruption until the next IDR.

### Decision
- **Global GTT reporting**: `n1c_query_info()` reports `gtt_reported_used(gSysHeldBytes, gSysPendingBytes, gttLim.cap)` under `Session::lock -> gVramPoolLock` without changing `rdna4n_info` ABI layout.
- **Hardware-general memory placement & non-destructive ring growth**: On Full-BAR GPUs, decode bitstream buffers prefer visible `DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT` VRAM with fallback across all compatible heaps; on Small-BAR GPUs and for encode, bitstreams prefer `HOST_CACHED` GTT. Session backing prefers pure `DEVICE_LOCAL` and avoids Small-BAR BAR0 until last resort. Ring bitstream and optimal-image growth allocate replacements before releasing old buffers and downgrade `2x` OOM to exact required bytes.
- **Process-wide import budget & staging spill**: `garnet_vt_import` enforces a `768 MiB` process-wide cap (`GARNET_VT_PROCESS_IMPORT_BUDGET`) with cross-session LRU eviction, single-retry OOM self-reclaim (covering `-ENOMEM` mapped to `VK_ERROR_INVALID_EXTERNAL_HANDLE`), and staging spill from cached GTT to visible VRAM.
- **Fail-closed pre-submit DPB invalidation**: All three decode frontends (`garnet_vt_engine.c`, `garnet_vt_decoder.c`, `GarnetMediaExtDecoder.m`) inspect failed pre-submit frames across H.264, HEVC, VP9, and AV1. Failures on DPB-mutating frames reset DPB state so decode resyncs cleanly at the next IDR/keyframe; failures on non-reference or non-VCL units leave DPB intact.

## 4. AppleGVA HEVC SPS/PPS Synthesis Layout (macOS 26): LTR, Main Still Picture, and Scaling Lists

- **Status**: Accepted (offline ASan/UBSan + live RX 9060 XT VCN 5.0 hardware verified: Tahoe + 136/136 system `.thumbnails/*.heic` decoded with zero AppleGVA errors)
- **Date**: 2026-12-17
- **Repos**: `Garnet` (`src/garnet-va-gva/garnet_va_gva_parameters.c`, `src/garnet-va-gva/tests/test-va-gva.c`, `src/garnet-vt/garnet_vt_h265.c`, `src/garnet-vt/tests/test-vt-codecs.c`)

### Context & Verification Evidence
- AppleGVA passes parsed HEVC sequence and picture parameter records to `GarnetVADriver.bundle` instead of raw VPS/SPS/PPS NAL units. `garnet_avd_hevc_headers()` reconstructs Annex-B headers for RADV Vulkan Video, and previously rejected:
  1. `long_term_ref_pics_present_flag` set at SPS record offset `0x8dd8`.
  2. `general_profile_idc == 3` (`HEVC Main Still Picture`, 8-bit 4:2:0, used by macOS 26 `NeptuneOneWallpaper.appex` Tahoe `thumbnail.heic` and 51 other system wallpaper thumbnails).
  3. `scaling_list_enabled_flag == 1` with `sps_scaling_list_data_present_flag == 0` (ITU-T H.265 Table 7-6 default scaling lists, used by 109 of 132 4:2:0 macOS 26 wallpaper thumbnails including Tahoe) and explicit SPS/PPS `scaling_list_data()` (`pps_scaling_list_data_present_flag == 1` at PPS `+0x00fc`, used by 57 of 136 system `.thumbnails/*.heic` wallpapers such as Big Sur and Catalina), causing ImageIO to fail `scheduleCommands` with `GARNET_AVD_ERR_CONTEXT_FAIL (10)` and render black thumbnails in System Settings.
- Read-only disassembly of `/System/Library/PrivateFrameworks/AppleGVA.framework/Versions/A/AppleGVA` on macOS 26.7.2 confirmed the exact layout written by the HEVC SPS parser (`__text+0xb21ac..0xb220a`, `__text+0xb239c..0xb259a`), the shared `parse_scaling_list_data` helper (`__text+0xb2858..0xb2cbd`), the up-right diagonal scan table builder (`__text+0xb00fa` -> `__text+0xb7ccc`), and the HEVC slice-header parser (`__text+0xb5a5a..0xb5c76`):
  - **SPS (`0x8e82` bytes)**:
    - `+0x0e34` (`uint32_t`): `log2_max_pic_order_cnt_lsb_minus4` (`0..12`; POC LSB bit width is `value + 4`).
    - `+0x1154` (`uint8_t`): `scaling_list_enabled_flag` (`0` or `1`).
    - `+0x1155` (`uint8_t`): `sps_scaling_list_data_present_flag` (`0` or `1`; written only when `+0x1154 != 0`).
    - `+0x1158` (`0x18dc` bytes, ending at `+0x2a34 = amp_enabled_flag`): parsed `scaling_list_data` record.
    - `+0x8dd8` (`uint8_t`): `long_term_ref_pics_present_flag` (`0` or `1`).
    - `+0x8ddc` (`uint32_t`): `num_long_term_ref_pics_sps` (`0..32`; AppleGVA rejects values `> 32`).
    - `+0x8de0` (`uint32_t[32]`): `lt_ref_pic_poc_lsb_sps[32]` (`0x8de0..0x8e5f`).
    - `+0x8e60` (`uint8_t[32]`): `used_by_curr_pic_lt_sps_flag[32]` (`0x8e60..0x8e7f`).
    - `+0x8e80` (`uint8_t`): `sps_temporal_mvp_enabled_flag`.
    - `+0x8e81` (`uint8_t`): `strong_intra_smoothing_enabled_flag`.
  - **PPS (`0x19e5` bytes)**:
    - `+0x00fc` (`uint8_t`): `pps_scaling_list_data_present_flag` (`0` or `1`).
    - `+0x0100` (`0x18dc` bytes, ending at `+0x19dc = lists_modification_present_flag`): identical parsed `scaling_list_data` record.
  - **Shared `scaling_list_data` record (`0x18dc` bytes; `sizeId = 0..3`, `idx = 0..5` for `sizeId < 3` and `0..1` for `sizeId == 3`)**:
    - `+0x0000` (`uint8_t[4][6]`): `scaling_list_pred_mode_flag[sizeId][idx]` (`0` = copy/default, `1` = explicit deltas).
    - `+0x0018` (`uint32_t[4][6]`): `scaling_list_pred_matrix_id_delta[sizeId][idx]` (`0..idx`).
    - `+0x0078` (`int32_t[2][6]`): `scaling_list_dc_coef_minus8[sizeId - 2][idx]` (`-7..247`, for `sizeId >= 2`).
    - `+0x00ac` (`uint32_t[4][6][64]`, `0x1800` bytes): `scaling_list[sizeId][idx][rasterIdx]` (`1..255`, scattered from H.265 up-right diagonal scan order into raster order).
    - `+0x18ac` (`uint32_t[2][6]`, `0x30` bytes): resolved `dc_coef[sizeId - 2][idx]`.

### Decision
- Synthesize SPS long-term reference picture tables, SPS default scaling lists (`+0x1154 == 1 && +0x1155 == 0`), and full SPS/PPS `scaling_list_data()` tables (`+0x1158` / `+0x0100`, both copy/default and explicit diagonal-scan delta modes) directly inside `garnet_avd_hevc_headers()` using the verified offsets, guarded by compile-time `_Static_assert` checks against the `0x8e82`-byte SPS and `0x19e5`-byte PPS records.
- Accept 8-bit 4:2:0 `HEVC Main Still Picture` (`general_profile_idc == 3`, a strict subset of Main Profile per ITU-T H.265 Annex A.3.4) in `garnet_avd_hevc_headers()` and `garnet_vt_h265.c`, mapping it to a `STD_VIDEO_H265_PROFILE_IDC_MAIN` Vulkan Video decode session in `garnet_vt_h265_decode_session()`.
- Fail closed before emitting headers if `profile_idc == 1` or `3` is paired with 10-bit depth, `pps_scaling_list_data_present_flag == 1` while `scaling_list_enabled_flag == 0`, any scaling-list flag or `pred_mode_flag` exceeds `1`, `pred_matrix_id_delta > idx`, `dc_coef_minus8` is outside `[-7, 247]`, any explicit coefficient is outside `[1, 255]`, `log2_max_pic_order_cnt_lsb_minus4 > 12`, `num_long_term_ref_pics_sps > 32`, any LTR flag byte exceeds `1`, or any `lt_ref_pic_poc_lsb_sps[i] >= (1u << (log2_max_pic_order_cnt_lsb_minus4 + 4))`.
- Keep macOS version/struct-size gating in `garnet_gva_guard_pure.h` strict so future OS upgrades cannot silently read shifted AppleGVA record offsets.

---

## 5. Automatic Encode Level and Display Audio Volume and Channel Order (`0.3.1`)

- Automatic encode level: lowest level satisfying picture size, sample rate, peak bitrate (Main tier) and reference count, fixed at session creation. An explicit level wins. Unknown frame rate keeps the device maximum; constant-QP sessions have no bitrate constraint. High tier is not selected.
- Display audio volume: hardware (VCP 0x62) when the monitor answers, otherwise gain in the PCM conversion with a 5 ms ramp. The path is chosen when the display appears and never switched while it stays connected, to avoid level jumps. In the software path the slider starts at 100%.
- Display audio channel order: describe the HDMI slot order (FL FR LFE FC RL RR RLC RRC) in the preferred channel layout rather than swapping samples on write. The system then knows what each slot is, the real-time path stays a straight copy, and there is one place that defines the order. The kernel only sets the InfoFrame channel allocation and does not remap.

## 6. Shared RADV in Its Own GPU Bundle (`0.4.0-alpha`)

- **Status**: Accepted (path and sandbox rules checked on macOS 26.7.2; Safari hardware decode with the new location not yet verified live)
- **Date**: 2026-12-29
- **Context**: The pure-native `GarnetMetal.bundle` carries no Vulkan code, but VideoToolbox, AppleGVA, OpenCL, and the Vulkan ICD still need RADV. `/Library/Application Support/Garnet/vulkan` was tried first. `sandbox_check` on the running `com.apple.WebKit.GPU` process denies `file-read-data` there and allows it under `/Library/GPUBundles`. Without RADV, Safari decoded 3840x2160 H.264 at 60 fps in software; a comparable x264 High stream reached 42.8 fps on the same CPU, and playback dropped to roughly one picture every 5 s.
- **Decision**: Install RADV at `/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib`. The payload keeps the flat signed `optional/vulkan/libvulkan_radeon.dylib`; the installers create the bundle directory and its `Info.plist`.
- **Rejected**: Putting RADV back into `GarnetMetal.bundle` breaks the zero-Vulkan rule for that bundle. Bundling a copy in `GarnetVADriver.bundle` duplicates the library.
- **Cost**: Creating the bundle for the first time needs Filesystem Protections disabled, like every other GPU bundle. Later upgrades replace the files in place.

## 7. JPEG 5.0 Engine Follows the Linux Start, Stop, and Ring Sequence (`0.4.0-alpha`)

- **Status**: Accepted (live decode verified on RX 9060 XT)
- **Date**: 2026-12-30
- **Context**: The first kernel half used ring-internal register offsets for MMIO, skipped the power island and clock gating, and never enabled ring fetch. The boot probe could not pass, and the fabric clock stayed at 2378 MHz instead of 2016 MHz. One memory-bound compute shader took 59.9 us per dispatch instead of 51.3 us, and idle board power rose from 26 W to 31 W.
- **Decision**: Follow Linux `jpeg_v5_0_0` for start and stop and `jpeg_v4_0_3` for ring packets, with one ring instance. The kernel copies each validated command buffer into its own VRAM slot, uses a separate VMID domain, and resets the engine when a job passes its deadline.
- **Evidence**: `test-jpeg-live` decodes ImageIO output on the GPU and compares it with the software decoder: 1920x1088 4:2:0 in 1.79 ms at 52.5 dB PSNR, 4096x2160 in 7.30 ms at 52.3 dB, and 640x480 gray at 63.5 dB, all including submit and wait.
- **Rejected**: Disabling the engine also restores the clock, but removes a working feature.
- **Open**: No VideoToolbox or ImageIO path submits JPEG work yet; only the live test uses the engine. A register-level cause for the raised fabric clock was not isolated.

---

## 8. Encoding Before Metal Is Loaded (`0.4.0-alpha`)

- **Status**: Accepted (H.264 verified live on RX 9060 XT; HEVC limit measured)
- **Date**: 2026-12-31
- **Context**: `libgarnetvt.dylib` registers its encoders when the Metal driver loads. In a program without Metal that happens only after VideoToolbox has chosen the encoder of the first session, so that session uses Apple's own plug-ins. Programs that already use Metal, and later sessions, get the Garnet encoders.
- **H.264**: Apple's plug-in reaches the GPU through `GarnetVADriver.bundle`. The bridge now follows its ring buffer, keyframes, QP and profile. 1920x1080 encodes at 34 fps with 56 dB PSNR. The Garnet encoder is several times faster: AppleGVA reads statistics with the CPU for every macroblock, and the time matches a buffer in VRAM (see [memory-and-uma.md](memory-and-uma.md)).
- **HEVC**: `AppleGVAHEVCEncoder.bundle` looks for eleven fixed Apple accelerator names and then loads `AMDRadeonVADriver2.bundle`. It cannot drive this GPU. By default the first session falls back to Apple's software encoder and works; only a first session that requires hardware fails, with -12903.
- **Decision**: Keep publishing `IOGVAHEVCEncode`. The default case works, and a session that requires hardware has no other encoder at that moment.
- **Rejected**: Declaring the Garnet encoders in a plug-in under `/Library/Video/Plug-Ins`. VideoToolbox did not find a test plug-in there.

## 9. H.264 Parameter Changes and Scaling Lists From AppleGVA (`0.4.0-alpha`)

- **Status**: Accepted (verified live on RX 9060 XT: 14 progressive conformance and encoder streams match a software decoder in every frame)
- **Date**: 2026-12-31
- **Context**: Some H.264 files decoded without an error but showed black frames. Two causes:
  1. A stream may bring a new PPS at any picture. The bridge rebuilt the whole session for every changed header and lost the reference pictures, so each later P or B picture failed until the next IDR picture.
  2. `garnet_avd_avc_headers()` refused SPS and PPS records with scaling lists.
- **Decision**: The bridge puts changed headers in front of the access unit and leaves the rest to `garnet_vt_decode_engine_submit()`. The engine rebuilds the session only for a new VPS or SPS. For a new PPS it waits for the frames in flight and replaces only the `VkVideoSessionParametersKHR`. H.264 keeps earlier PPS ids, so a stream that alternates between two of them does not wait. HEVC replaces the whole set each time.
- **Record layout** (32-bit words, read from live records of streams with known lists): the scaling block starts at SPS `+0x40` and PPS `+0xbc`. It holds the matrix flag, eight list flags, six 4x4 and two 8x8 lists in coded order, and eight default flags.
- **Limits**: AppleGVA does not offer interlaced, monochrome or multi-slice-group H.264 to this driver. macOS decodes those in software.

## 10. HEVC Reference Retention, BLA, PCM, and Hidden Pictures (`0.4.0-alpha`)

- **Status**: Accepted (verified live on RX 9060 XT with 59 8-bit conformance streams against a software decoder)
- **Date**: 2026-12-31
- **Context**: Several valid HEVC streams showed black frames or stopped with an error although macOS decodes them in software.
- **Decision**:
  1. Every decoded picture stays in the DPB until the reference picture set of a later picture drops it (H.265 8.3.2). A sub-layer non-reference picture (`TRAIL_N`, `TSA_N`, ...) is only unused by its own temporal sub-layer; a higher one may refer to it.
  2. The slices of a BLA picture go to the decoder with the NAL unit type of a CRA picture. After a session reset the VCN firmware shows a BLA picture and all that follow it black. The slice syntax is the same, and the reset already discards the old references.
  3. A picture with `pic_output_flag = 0` is decoded. The VideoToolbox plug-in reports it as dropped; for AppleGVA, macOS decides.
  4. PCM blocks are supported. The AppleGVA SPS record holds `pcm_enabled_flag` at `+0x2a36`, both bit depths minus 1 at `+0x2a38` and `+0x2a3c`, the block size values at `+0x2a40` and `+0x2a44`, and `pcm_loop_filter_disabled_flag` at `+0x2a48`.
- **Limit**: Apple's HEVC hardware decoder does not accept a format description with a changed PPS. A program must then create a new session, and pictures up to the next key frame are lost. The driver never sees this case.

---

## Change Log
- `2026-12-31`: Recorded the HEVC rules for reference retention, BLA, PCM and hidden pictures.
- `2026-12-31`: Recorded H.264 parameter changes without a session rebuild and the scaling list layout.
- `2026-12-31`: Recorded how the first encode session of a program without Metal works.
- `2026-12-30`: Corrected the JPEG 5.0 kernel sequence and bitstream alignment, and added a live decode test.
- `2026-12-29`: Moved the shared RADV dylib to `GarnetVulkan.bundle` so sandboxed video processes can read it.
- `2026-12-17`: Added verified macOS 26 `AppleGVA.framework` HEVC SPS/PPS `scaling_list_data` (`+0x1158`/`+0x0100`, `0x18dc` B) and `Main Still Picture` (`profile_idc = 3`) synthesis/decode support for HEIC thumbnails.
- `2026-12-17`: Recorded verified macOS 26 `AppleGVA.framework` HEVC LTR SPS layout (`0x8dd8`/`0x8ddc`/`0x8de0`/`0x8e60`) and fail-closed synthesis rules.
- `2026-12-12`: Documented adaptive `GarnetVT` memory placement, `768 MiB` process-wide import budget, global `QueryInfo.gtt_used` reporting, and pre-submit DPB invalidation.
- `2026-12-12`: Documented flat 2-B H.264 default decision based on Premiere Pro / MainConcept `mc_mux_mp4` `sdtp` hardware evidence.
- `2026-12-10`: Created functional-domain wrapper indexing existing [ADR-0001](../adr/0001-defer-vcn5-native-decode.md) without breaking legacy links.
