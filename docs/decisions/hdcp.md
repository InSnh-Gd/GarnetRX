# HDCP and PSP DTM engineering decisions

Domain-organized trade-offs for DCN 4.01 HDCP 1.4 / 2.3 and PSP v14.0.2 / v14.0.3 DTM + HDCP Trusted Application integration (`src/garnet/src/dcn/dcn41_hdcp_hw*`, `src/garnet/src/GarnetPrimaryFbCore.cpp`, `src/garnet/src/GarnetDisplayNub.cpp`). Live hardware HDCP sign-off remains pending on silicon.

## 1. Secondary encoder transport flags resolved in-kernel without changing `GarnetDisplayOps.h`

- **Problem**: `GarnetDisplayNub::syncSecondaryHdcpBinding()` previously passed hardcoded `isHpo = false, isFrl = false` into `DisplayHdcpController::bindHead()`. On a live secondary HDMI 2.1 FRL or DP 2.0/2.1 UHBR link, PSP DTM received `TaDtmEncoderType::Dig` (`0x10`) instead of `Frl` / `Dp2`, causing PSP security hardware cross-checks to fail `FIRST_PART` authentication while single-display primary links succeeded.
- **Decision**: Expose `rdna4dcn::secondary_link_encoder_flags(displayIndex, &isHpo, &isFrl)` from `dcn41_hdmi_auto.{h,cpp}` (reading the live secondary slot's HDMI transport and trained DP link rate under `gAutoLock`) and consume it inside `GarnetDisplayNub::syncSecondaryHdcpBinding()`.
- **Trade-off**: Preserves the byte-identical `GarnetDisplayOps.h` ABI shared between `Garnet.kext` and `GarnetAccel.kext` without adding fields to `GarnetDispSnap`.

## 2. 1-based DTM topology indices, explicit PHY/DIO IDs, and eager multi-head registration

- **Problem**: `fill_dtm_topology_v2/v3` previously wrote 0-based `otg` and `aux_or_ddc` directly into `controller` and `ddc_line`, inferred `phy_id` and `dio_output_id` from `binding.link` even when HPO stream/link encoder indices differed from the physical transmitter index, encoded `link_hdcp_cap` from the policy version cap (`3`), and registered DTM topology lazily only when a head ran `step_cap_probe`.
- **Decision**:
  - Encode `controller = binding.otg + 1` (`CONTROLLER_ID_D0 == 1`) and `ddc_line = binding.aux_or_ddc + 1` in both `TopologyUpdateV3` and `TopologyUpdateV2`, matching upstream `amdgpu_dm_hdcp` / `hdcp_psp.c`.
  - Pass explicit `phy_id`, `dio_output_id`, `dio_output_type`, and binary `link_hdcp_cap` (`1` or `0`) via `HdcpHeadBinding`, sourcing the primary head's physical transmitter index from `fActiveOutput.link`.
  - Register DTM topology eagerly for all bound, connected heads whenever PSP TAs are ready (`bindHead`, `onModesetComplete`, `onDpmsWake`, and on initial TA load in `setHdcpStateAttr`), tracking per-head `dtmRegistered` so `cbDtmUpdateTopology` skips duplicate enable commands and teardown cleanly deactivates each head.
- **Trade-off**: Ensures PSP DTM always sees the full active multi-display topology before any head initiates HDCP authentication, without loading PSP TAs until HDCP is actually requested or active.

## 3. Per-head asynchronous `thread_call` authentication and shared-shmem locking invariant

- **Problem**: Running `runAuthLoopLocked` synchronously inside `setHdcpStateAttr()` held the `'sHDC'` caller thread for up to 8 s (`kAuthMaxWallBudgetMs`) and contended on the controller's global `fLock` with sibling heads' HPD/VBL `bindHead` updates. In addition, modeset/DPMS resets cleared active authentication without automatically re-arming heads whose `authDesired` remained set.
- **Decision**:
  - Dispatch authentication from `setHdcpStateAttr(head, 1)`, `onModesetComplete`, and `onDpmsWake` onto a per-head `thread_call_t` (`fAuthCall[head]`) guarded by atomic `fAuthPending` / `fAuthWorkerActive` / `fAuthInFlight` / `fAuthStopping` state, with deterministic `runPendingAuthWork()` stepping for host tests.
  - Drain and cancel all workers outside `fLock` before head teardown, TA unload, or shmem release in `onS3Suspend()`, `onShutdown()`, `detachDriver()`, and `setHwOps()`.
  - Keep `invokeDtmCmdLocked()` and `invokeHdcpCmdLocked()` strictly non-sleeping under `fLock` (fill -> invoke -> readback completes atomically before dropping `fLock` across handshake poll sleeps), protecting the single shared host/VRAM TA scratch buffers across concurrent heads.
- **Trade-off**: `setHdcpStateAttr(head, 1)` returns immediately once TAs are ready and auth is queued, relying on `getHdcpStateAttr()` / telemetry to report authenticated state once the handshake finishes.
