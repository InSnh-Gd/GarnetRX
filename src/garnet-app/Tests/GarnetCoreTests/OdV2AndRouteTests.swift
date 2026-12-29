// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Offline unit tests for OverDrive V2 ABI encoding/decoding, garnet:// URL
// route parsing, and per-app MPS FP32 exact mode / SMU profile fields.

import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runOdV2AndRouteTests(check: (String, Bool) -> Void) {
    // 1. RDNA4OdV2Request 96-byte encoding and overvolt rejection.
    let validReq = RDNA4OdV2Request(
        op: RDNA4OdV2ABI.opSetV2,
        v1Flags: 0,
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset | RDNA4OdV2ABI.flagHasGfxclkOffset
            | RDNA4OdV2ABI.flagHasSoftGfxclk | RDNA4OdV2ABI.flagHasBusyBoost,
        vfOffsetMv: [-30, -40, -50, -60, -55, -50],
        gfxclkFoffsetMhz: 100,
        softMinMhz: 700,
        softMaxMhz: 2600,
        busyBoost: true
    )
    let encoded = validReq.encode()
    check("RDNA4OdV2Request encodes to 96 bytes", encoded?.count == 96)
    if let b = encoded {
        check("RDNA4OdV2Request sets version 2 at offset 0", b[0] == 2 && b[1] == 0)
        check("RDNA4OdV2Request sets op 5 at offset 4", b[4] == 5)
        check("RDNA4OdV2Request sets v2_flags at offset 48", b[48] == 0x0F)
        check("RDNA4OdV2Request sets busy_boost=1 at offset 70", b[70] == 1)
    }

    let overvoltReq = RDNA4OdV2Request(
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset,
        vfOffsetMv: [0, 0, 5, 0, 0, 0]
    )
    check("RDNA4OdV2Request rejects positive voltage offset", overvoltReq.encode() == nil)

    let deepUvReq = RDNA4OdV2Request(
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset,
        vfOffsetMv: [-125, 0, 0, 0, 0, 0]
    )
    check("RDNA4OdV2Request rejects undervolt below -120 mV", deepUvReq.encode() == nil)

    // 2. RDNA4OdV2StateSnapshot 256-byte decoding.
    var rawState = [UInt8](repeating: 0, count: 256)
    rawState[128] = 0x78 // v2_caps
    rawState[148] = UInt8(bitPattern: Int8(-90))
    rawState[149] = 0xFF // -90 in little-endian int16
    rawState[166] = 1    // busy_boost_enabled
    rawState[168] = 2    // rollback_state = TRIPPED
    rawState[172] = 1    // rollback_reason = GPU_RESET
    rawState[176] = 2    // unclean_boot_count = 2
    let decoded = RDNA4OdV2StateSnapshot.decode(rawState)
    check("RDNA4OdV2StateSnapshot decodes 256B state", decoded != nil)
    if let d = decoded {
        check("RDNA4OdV2StateSnapshot decodes signed vfOffsetMinMv (-90)", d.vfOffsetMinMv == -90)
        check("RDNA4OdV2StateSnapshot decodes rollback TRIPPED + GPU_RESET",
              d.rollbackState == RDNA4OdV2ABI.rollbackTripped && d.rollbackReason == 1 && d.uncleanBootCount == 2)
    }

    // 3. garnet:// URL scheme parser.
    check("garnet://tab/cooling parses",
          GarnetURLRoute.parse(URL(string: "garnet://tab/cooling")!) == .openTab("cooling"))
    check("garnet://hud/hide parses",
          GarnetURLRoute.parse(URL(string: "garnet://hud/hide")!) == .hudHide)
    check("garnet://profile/apply/quiet-3d parses",
          GarnetURLRoute.parse(URL(string: "garnet://profile/apply/quiet-3d")!) == .applyProfile("quiet-3d"))
    check("garnet:// URL rejects query parameters (no raw voltage/clock)",
          GarnetURLRoute.parse(URL(string: "garnet://profile/apply/quiet?mv=-50")!) == nil)
    check("garnet:// URL rejects traversal profile names",
          GarnetURLRoute.parse(URL(string: "garnet://profile/apply/..bad")!) == nil)
    check("garnet:// URL rejects unknown tab",
          GarnetURLRoute.parse(URL(string: "garnet://tab/secret")!) == nil)

    // 4. AppPerformanceProfile mpsFP32Exact emits GARNET_MPS_FP32_MODE=exact.
    let prof = AppPerformanceProfile(id: "com.example.ai", displayName: "AI", mpsFP32Exact: true, smuProfileName: "compute")
    let env = AppColdCacheConfig.profileEnvironmentOverrides(for: prof, baseEnv: [:])
    check("AppPerformanceProfile mpsFP32Exact sets GARNET_MPS_FP32_MODE=exact",
          env[AppColdCacheConfig.envMpsFP32Mode] == "exact")
    let defaultProf = AppPerformanceProfile(id: "com.example.def", displayName: "Def")
    let defaultEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: defaultProf, baseEnv: [:])
    check("Default AppPerformanceProfile leaves GARNET_MPS_FP32_MODE unset",
          defaultEnv[AppColdCacheConfig.envMpsFP32Mode] == nil)
}
