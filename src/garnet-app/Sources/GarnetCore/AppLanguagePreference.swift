// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import Foundation

/// User-selectable UI language for `Garnet.app`.
///
/// Scope is deliberately narrow: the app ships exactly two copy tables (English and
/// Simplified Chinese) so the persisted value is a plain string and resolution is a
/// pure function that the offline test suite can exercise without a running app.
public enum AppLanguagePreference: String, CaseIterable, Identifiable, Codable, Sendable {
    case system
    case english
    case simplifiedChinese

    public var id: String { rawValue }

    /// `UserDefaults` key holding the raw value of the selection.
    public static let userDefaultsKey = "GarnetAppLanguage"

    /// Resolve the concrete copy table to render.
    ///
    /// `.system` follows the first preferred language only: macOS lists the most
    /// preferred language first, so a user whose first language is English with a
    /// Chinese fallback still gets English. Unknown or empty lists fall back to
    /// English.
    public func resolve(preferredLanguages: [String] = Locale.preferredLanguages) -> ResolvedAppLanguage {
        switch self {
        case .english:
            return .english
        case .simplifiedChinese:
            return .simplifiedChinese
        case .system:
            guard let first = preferredLanguages.first else { return .english }
            return first.lowercased().hasPrefix("zh") ? .simplifiedChinese : .english
        }
    }

    /// Load the saved preference, falling back to `.system` for missing or unknown values.
    public static func load(from defaults: UserDefaults = .standard) -> AppLanguagePreference {
        guard let raw = defaults.string(forKey: userDefaultsKey),
              let saved = AppLanguagePreference(rawValue: raw) else {
            return .system
        }
        return saved
    }

    /// Persist this preference under ``userDefaultsKey``.
    public func save(to defaults: UserDefaults = .standard) {
        defaults.set(rawValue, forKey: Self.userDefaultsKey)
    }
}

/// The language whose copy table is actually rendered.
public enum ResolvedAppLanguage: String, Equatable, Sendable {
    case english
    case simplifiedChinese
}
