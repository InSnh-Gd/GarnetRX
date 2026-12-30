// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// CLI subcommands for unprivileged JSON telemetry, OverDrive V2 status/control,
// and MPS FP32 precision mode.

import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

enum OdV2CLI {
    static func runTelemetry(args: [String]) -> Int32 {
        let wantsJson = args.contains("--json")
        guard let snap = GarnetReadOnlyTelemetryReader.readSnapshot(gpuIndex: 0) else {
            fputs("garnetctl telemetry: unable to open read-only telemetry client\n", stderr)
            return 1
        }
        if wantsJson {
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys]
            if let data = try? enc.encode(snap), let text = String(data: data, encoding: .utf8) {
                print(text)
                return 0
            }
            return 1
        }
        print("GFXCLK: \(snap.gfxclkMhz) MHz (activity \(snap.gfxActivityPct)%)")
        print("Temp Edge/Hotspot/Mem: \(snap.tempEdgeC) C / \(snap.tempHotspotC) C / \(snap.tempMemC) C")
        print("Power Socket/Board: \(snap.socketPowerW) W / \(snap.boardPowerW) W")
        print("Fan: \(snap.fanRpm) RPM (\(snap.fanPwmPct)%)")
        let usedMiB = snap.vramUsedBytes / (1024 * 1024)
        let totalMiB = snap.vramTotalBytes / (1024 * 1024)
        print("VRAM: \(usedMiB) / \(totalMiB) MiB")
        return 0
    }

    static func runOdV2(args: [String]) -> Int32 {
        let sub = args.first ?? "status"
        switch sub {
        case "status":
            guard let snap = GarnetReadOnlyTelemetryReader.readSnapshot(gpuIndex: 0),
                  let od = snap.odV2 else {
                fputs("garnetctl od-v2: OverDrive V2 state unavailable\n", stderr)
                return 1
            }
            if args.contains("--json") {
                let enc = JSONEncoder()
                enc.outputFormatting = [.prettyPrinted, .sortedKeys]
                if let data = try? enc.encode(od), let text = String(data: data, encoding: .utf8) {
                    print(text)
                    return 0
                }
                return 1
            }
            let vfList = od.vfOffsetMv.map { "\($0)" }.joined(separator: ",")
            print("VF Offset (mV): [\(vfList)] (bounds \(od.vfOffsetMinMv)..\(od.vfOffsetMaxMv) mV)")
            print("GFXCLK Offset (MHz): \(od.gfxclkFoffsetMhz) (bounds \(od.gfxclkFoffsetMinMhz)..\(od.gfxclkFoffsetMaxMhz) MHz)")
            print("Soft GFXCLK (MHz): \(od.softMinMhz)..\(od.softMaxMhz) (DPM \(od.dpmMinMhz)..\(od.dpmMaxMhz) MHz)")
            print("Smart Busy Boost: enabled=\(od.busyBoostEnabled) active=\(od.busyBoostActive)")
            print("Rollback: state=\(od.rollbackState) reason=\(od.rollbackReason) uncleanBoots=\(od.uncleanBootCount) killSwitch=\(od.killSwitch)")
            print("Control Helper: \(GarnetControlXPCClient.helperStatus().rawValue)")
            return 0
        case "helper-status":
            print("Control Helper: \(GarnetControlXPCClient.helperStatus().rawValue)")
            return 0
        default:
            print("Usage: garnetctl od-v2 status [--json] | helper-status")
            return 0
        }
    }

    static func runMpsFP32(args: [String]) -> Int32 {
        let sub = args.first ?? "status"
        switch sub {
        case "status":
            let cur = ProcessInfo.processInfo.environment[AppColdCacheConfig.envMpsFP32Mode] ?? "default"
            print("GARNET_MPS_FP32_MODE: \(cur)")
            return 0
        default:
            print("Usage: garnetctl mps-fp32 status")
            return 0
        }
    }
}
