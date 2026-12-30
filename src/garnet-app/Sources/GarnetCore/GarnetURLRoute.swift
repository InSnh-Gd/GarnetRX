// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure URL route parser for the garnet:// URL scheme.
// URLs may only navigate tabs, toggle the menu bar HUD, or select an existing
// named profile. Raw voltage, clock, or power-limit parameters are rejected.

import Foundation

public enum GarnetURLRoute: Equatable, Sendable {
    case openTab(String)
    case hudShow
    case hudHide
    case hudToggle
    case applyProfile(String)

    public static let allowedTabs: Set<String> = [
        "overview", "cooling", "display", "apps",
        "vulkan", "metalfx", "install", "opencore", "diagnostics"
    ]

    public static func isValidProfileName(_ name: String) -> Bool {
        guard !name.isEmpty, name.count <= 64 else { return false }
        for scalar in name.unicodeScalars {
            let v = scalar.value
            let ok = (v >= 0x30 && v <= 0x39)
                || (v >= 0x41 && v <= 0x5A)
                || (v >= 0x61 && v <= 0x7A)
                || v == 0x2D || v == 0x5F || v == 0x2E
            if !ok { return false }
        }
        return !name.contains("..")
    }

    public static func parse(_ url: URL) -> GarnetURLRoute? {
        guard url.scheme?.lowercased() == "garnet" else { return nil }
        // Reject query strings so untrusted URLs cannot smuggle raw voltage/clock parameters.
        if let q = url.query, !q.isEmpty { return nil }
        guard let host = url.host?.lowercased(), !host.isEmpty else { return nil }
        let comps = url.pathComponents.filter { $0 != "/" }

        switch host {
        case "tab":
            guard comps.count == 1 else { return nil }
            let tab = comps[0].lowercased()
            guard allowedTabs.contains(tab) else { return nil }
            return .openTab(tab)
        case "hud":
            guard comps.count == 1 else { return nil }
            switch comps[0].lowercased() {
            case "show": return .hudShow
            case "hide": return .hudHide
            case "toggle": return .hudToggle
            default: return nil
            }
        case "profile":
            guard comps.count == 2, comps[0].lowercased() == "apply" else { return nil }
            let name = comps[1]
            guard isValidProfileName(name) else { return nil }
            return .applyProfile(name)
        default:
            return nil
        }
    }
}
