# Control C ABI & Privileged XPC Helper Decisions

Domain ledger for `libgarnetctl` (`GarnetControlABI.h`) and the `SMAppService` privileged XPC LaunchDaemon (`org.garnet.ctl-helper`).

## 1. Split Unprivileged Read / Privileged XPC Write Architecture

- **Status**: Active (Linux host-CPU unit-tested; macOS `SMAppService` registration, XPC code-signature check, and live `libgarnetctl` calls `UNTESTED / RELEASE-BLOCKING`)
- **Context**: Third-party HUDs, status-bar tools, and tuning utilities need a stable, versioned C interface to read live RDNA 4 telemetry without root while optionally writing SMU OverDrive V2 / HDR settings after explicit user approval—without exposing arbitrary MMIO/VRAM/IB access.
- **Decision**:
  1. Ship `src/garnet-ctl/include/GarnetControlABI.h` (`GARNET_CTL_ABI_MAJOR = 1`, `MINOR = 0`) with size-prefixed structs (`struct_size`) for forward compatibility and runtime `garnet_ctl_abi_version()`.
  2. Route all read calls (`garnet_ctl_read_telemetry`, `garnet_ctl_read_vram_stats`, `garnet_ctl_read_od_v2`) directly over the unprivileged `'GRTM'` (`RDNA4_UC_TYPE_TELEMETRY`) kernel client with zero XPC overhead.
  3. Route privileged write calls (`garnet_ctl_set_od_v2`, `garnet_ctl_reset_od_stock`, `garnet_ctl_ack_od_rollback`, `garnet_ctl_set_hdr_refwhite`, `garnet_ctl_apply_profile`) over Mach XPC (`org.garnet.ctl-helper`) to a root `SMAppService` LaunchDaemon bundled inside `Garnet.app`.
  4. In `garnet_ctl_daemon.m`, verify every incoming XPC message's `audit_token_t` code signature via `SecCodeCreateWithXPCMessage` + `SecCodeCheckValidity`, authorize only built-in `org.garnet.app`/`org.garnet.cli` or entries in root-owned non-symlink `0644` `/Library/Application Support/Garnet/ctl-allowlist.txt`, rate-limit writes via a token bucket, validate wire payloads via `garnet_ctl_pure.h`, and forward only `OdV2Set`/`FanSet`/`HdrRefWhiteSet` to type-0 `GarnetUserClient`.
- **Consequences**: Non-root third-party apps can read telemetry immediately and write validated SMU/HDR settings only after one-time user approval, while the kernel continues to enforce all hardware SKU ceilings, undervolt-only clamping, and dual anti-brick rollback guards.
