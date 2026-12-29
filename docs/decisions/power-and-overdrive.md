# Power & OverDrive Decisions

Domain ledger for SMU 14.0.2/14.0.3 OverDrive V2 tuning, GFXCLK soft range integration with `IdleDpmGovernor`, Smart Busy Boost, and dual anti-brick rollback.

## 1. Lean Undervolt-Only OverDrive V2 Surface

- **Status**: Active (Linux host-CPU unit-tested; live RX 9060 XT and Navi 48 hardware validation `UNTESTED / RELEASE-BLOCKING`)
- **Context**: RDNA 4 boards expose `OverDriveTable_t` controls for GFX VF offsets, `GfxclkFoffset`, `UclkFmax`, `Ppt`, fan curves, and Zero-RPM, plus SMU `SetSoftMinByFreq`/`SetSoftMaxByFreq` and `SetPptLimit(0x32)`. Exposing positive voltage offsets risks silicon degradation; exposing `UclkFmax` memory overclocking conflicts with FAMS2 display P-state switching on high-refresh monitors; exposing `SetPptLimit(0x32)` alongside OverDrive `Ppt` percentage offsets causes stacked power-limit ambiguity.
- **Decision**:
  1. Extend the OverDrive ABI with prefix-compatible `RDNA4OdRequestV2` (96 B) and `RDNA4OdStateV2` (256 B) on selectors `28` (`OdV2Get`) and `29` (`OdV2Set`), preserving the 48-byte V1 request and 128-byte V1 state unchanged.
  2. Restrict GFX VF tuning (`VoltageOffsetPerZoneBoundary[0..5]`) strictly to undervolting: every zone is bounded to `[max(boardMin, -120 mV), 0 mV]` parsed from live `COMBO_PPTABLE` limits with distinct SMU 14.0.2 (`<= 0x33`) and SMU 14.0.3 (`<= 0x36`) interface ceilings. Positive offsets are rejected.
  3. Support `GfxclkFoffset` within live board limits, `SetSoftMinByFreq`/`SetSoftMaxByFreq` bounded by live `GetDpmFreqByIndex` min/max clocks, existing OverDrive `PPT%`, fan curve/Zero-RPM, and Smart Busy Boost (sustained non-WindowServer compute/3D only; desktop compositing and VCN video playback are excluded).
  4. Explicitly exclude `UclkFmax` memory overclocking and `SetPptLimit(0x32)` wattage overrides.
- **Consequences**: Users get safe real-time undervolting, frequency offset, and soft clock bounds without overvolt or FAMS2/PPT conflicts.

## 2. `IdleDpmGovernor` Soft-Range Preservation & Dual Anti-Brick Rollback

- **Status**: Active (Linux host-CPU unit-tested; live hardware soak `UNTESTED / RELEASE-BLOCKING`)
- **Context**: `IdleDpmGovernor` toggles `SMUPowerState::Low` (600 MHz cap) and `SMUPowerState::Auto` (previously unclamping to `0xFFFF`), including on user-queue wakes. Unconditional `0xFFFF` unclamping would erase a user's `SoftMax` ceiling, while unconditional `600 MHz` capping would violate a user's `SoftMin` floor. Furthermore, an unstable undervolt can cause GPU hangs or boot loops if persisted settings replay blindly.
- **Decision**:
  1. Route all `smu_set_power_state()` transitions through `rdna4pwr::resolve_power_state_gfxclk_range()`: `Auto`/`Nominal` restore the active user `[minMhz, maxMhz]` range (falling back to `[0, 0xFFFF]` at stock), and `Low` clamps the 600 MHz idle ceiling against user `minMhz`/`maxMhz` while keeping the 16 ms / 8 ms user-queue watch timer unchanged.
  2. Persist a compact `garnet-od-state` NVRAM marker (`r=<0|1>;u=<n>;t=<0|1>;c=<reason>`) only on state transitions via `IODTNVRAM` properties. Applying non-stock V2 settings sets `r=1`; clean shutdown or stock reset clears `r=0`.
  3. Trip rollback to stock (`RDNA4_OD_ROLLBACK_TRIPPED`) on either two consecutive unclean boots (`r=1` found at start) or any GPU ring/full reset (dispatched via a deferred `thread_call` outside Rank 1–4 locks and `irqWorkLoop`). While tripped, persisted boot-time replays (`RDNA4_OD_V2_FLAG_PERSISTED`) are refused until the user explicitly acknowledges (`RDNA4_OD_V2_FLAG_ACK_ROLLBACK`).
  4. Honor `garnet-od=0` as an unconditional boot-arg kill-switch (`RDNA4_OD_ROLLBACK_DISABLED`).
- **Consequences**: Unstable undervolts self-heal automatically on GPU reset or repeated crashes without stranding the host in a boot loop, and idle power management coexists cleanly with user soft clock bounds.
