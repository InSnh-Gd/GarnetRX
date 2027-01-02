// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// CLI subcommands for unprivileged JSON telemetry, OverDrive V2 status/control,
// SMAppService helper registration, and MPS FP32 precision mode.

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
        case "register-helper":
            switch GarnetControlXPCClient.registerHelper() {
            case .success(let st):
                print("Control Helper: \(st.rawValue)")
                if st == .requiresApproval {
                    print("Approve Garnet in System Settings -> General -> Login Items & Extensions -> Allow in the Background.")
                }
                return 0
            case .failure(let err):
                fputs("garnetctl od-v2 register-helper failed: \(err.localizedDescription)\n", stderr)
                return 1
            }
        case "unregister-helper":
            switch GarnetControlXPCClient.unregisterHelper() {
            case .success(let st):
                print("Control Helper: \(st.rawValue)")
                return 0
            case .failure(let err):
                fputs("garnetctl od-v2 unregister-helper failed: \(err.localizedDescription)\n", stderr)
                return 1
            }
        case "reset":
            let res = GarnetControlXPCClient.resetOdStock(gpuIndex: 0)
            if res.applied {
                print("OverDrive V2 reset to stock defaults.")
                return 0
            }
            fputs("garnetctl od-v2 reset: \(res.message)\n", stderr)
            return 1
        case "ack-rollback":
            let res = GarnetControlXPCClient.ackOdRollback(gpuIndex: 0)
            if res.applied {
                print("OverDrive V2 rollback acknowledged.")
                return 0
            }
            fputs("garnetctl od-v2 ack-rollback: \(res.message)\n", stderr)
            return 1
        case "apply-profile":
            guard args.count >= 2 else {
                fputs("Usage: garnetctl od-v2 apply-profile <name>\n", stderr)
                return 2
            }
            let res = GarnetControlXPCClient.applyNamedProfile(args[1], gpuIndex: 0)
            if res.applied {
                print(res.message)
                return 0
            }
            fputs("garnetctl od-v2 apply-profile: \(res.message)\n", stderr)
            return 1
        case "set":
            return runSetOdV2(args: Array(args.dropFirst()))
        default:
            print("Usage: garnetctl od-v2 status [--json] | helper-status | register-helper | unregister-helper | reset | ack-rollback | apply-profile <name> | set [--vf-mv <mV>] [--gfxclk-offset <MHz>] [--soft-min <MHz>] [--soft-max <MHz>] [--busy-boost on|off]")
            return 0
        }
    }

    private static func runSetOdV2(args: [String]) -> Int32 {
        var req = GarnetControlOdV2WireRequest(op: RDNA4OdV2ABI.opSetV2)
        var i = 0
        while i < args.count {
            let tok = args[i]
            switch tok {
            case "--vf-mv":
                guard i + 1 < args.count, let mv = Int16(args[i + 1]), mv <= 0, mv >= RDNA4OdV2ABI.vfFloorMv else {
                    fputs("garnetctl od-v2 set: --vf-mv expects an undervolt offset in \(RDNA4OdV2ABI.vfFloorMv)..0\n", stderr)
                    return 2
                }
                req.vfOffsetMv = Array(repeating: mv, count: RDNA4OdV2ABI.vfZoneCount)
                req.v2Flags |= RDNA4OdV2ABI.flagHasVfOffset
                i += 2
            case "--gfxclk-offset":
                guard i + 1 < args.count, let mhz = Int16(args[i + 1]) else {
                    fputs("garnetctl od-v2 set: --gfxclk-offset expects an integer MHz offset\n", stderr)
                    return 2
                }
                req.gfxclkFoffsetMhz = mhz
                req.v2Flags |= RDNA4OdV2ABI.flagHasGfxclkOffset
                i += 2
            case "--soft-min":
                guard i + 1 < args.count, let mhz = UInt16(args[i + 1]) else {
                    fputs("garnetctl od-v2 set: --soft-min expects an unsigned MHz clock\n", stderr)
                    return 2
                }
                req.softMinMhz = mhz
                req.v2Flags |= RDNA4OdV2ABI.flagHasSoftGfxclk
                i += 2
            case "--soft-max":
                guard i + 1 < args.count, let mhz = UInt16(args[i + 1]) else {
                    fputs("garnetctl od-v2 set: --soft-max expects an unsigned MHz clock\n", stderr)
                    return 2
                }
                req.softMaxMhz = mhz
                req.v2Flags |= RDNA4OdV2ABI.flagHasSoftGfxclk
                i += 2
            case "--busy-boost":
                guard i + 1 < args.count else {
                    fputs("garnetctl od-v2 set: --busy-boost expects on or off\n", stderr)
                    return 2
                }
                switch args[i + 1].lowercased() {
                case "on", "1", "true": req.busyBoost = true
                case "off", "0", "false": req.busyBoost = false
                default:
                    fputs("garnetctl od-v2 set: --busy-boost expects on or off\n", stderr)
                    return 2
                }
                req.v2Flags |= RDNA4OdV2ABI.flagHasBusyBoost
                i += 2
            default:
                fputs("garnetctl od-v2 set: unknown option \(tok)\n", stderr)
                return 2
            }
        }
        guard req.v2Flags != 0 else {
            fputs("garnetctl od-v2 set: specify at least one setting (--vf-mv, --gfxclk-offset, --soft-min/--soft-max, or --busy-boost)\n", stderr)
            return 2
        }
        let res = GarnetControlXPCClient.setOdV2(req, gpuIndex: 0)
        if res.applied {
            print(res.message)
            return 0
        }
        fputs("garnetctl od-v2 set: \(res.message)\n", stderr)
        return 1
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

    static func runUmqStatus(args: [String]) -> Int32 {
        let wantsJson = args.contains("--json")
        guard let snap = GarnetReadOnlyTelemetryReader.readUmqSnapshot(gpuIndex: 0) else {
            fputs("garnetctl umq-status: unable to read UMQ snapshot from read-only telemetry client\n", stderr)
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
        print("UMQ Status: ready=\(snap.isReady ? 1 : 0) quarantined=\(snap.isQuarantined ? 1 : 0) s3Quiesced=\(snap.isS3Quiesced ? 1 : 0) gangQuantumUs=\(snap.gangQuantumUs)")
        print("Totals: active=\(snap.totalActive) computeMapped=\(snap.totalComputeMapped) gfxMapped=\(snap.totalGfxMapped) tombstoned=\(snap.totalTombstoned) unmapUnconfirmed=\(snap.totalUnmapUnconfirmed)")
        if snap.entries.isEmpty {
            print("(no active or tombstoned UMQ slots)")
            return 0
        }
        print("slot sess qid type pid mapped tomb unconf rptr wptr lastW pending")
        for q in snap.entries {
            let rptrHex = String(format: "0x%08llx", q.rptr)
            let wptrHex = String(format: "0x%08llx", q.wptr)
            let lastHex = String(format: "0x%08llx", q.lastObservedWptr)
            print("\(q.slotIndex) \(q.sessionSlot) \(q.queueId) \(q.queueTypeName) \(q.pid) \(q.isHwMapped ? 1 : 0) \(q.isTombstoned ? 1 : 0) \(q.isUnmapUnconfirmed ? 1 : 0) \(rptrHex) \(wptrHex) \(lastHex) \(q.pendingDwords)")
        }
        return 0
    }
}
