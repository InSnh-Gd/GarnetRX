// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runAppLanguagePreferenceTests(check: (String, Bool) -> Void) {
    // 1. System mode follows the first preferred language.
    check("System language resolves zh-Hans-CN to Simplified Chinese",
          AppLanguagePreference.system.resolve(preferredLanguages: ["zh-Hans-CN", "en-US"]) == .simplifiedChinese)
    check("System language resolves zh-Hant-TW to Simplified Chinese",
          AppLanguagePreference.system.resolve(preferredLanguages: ["zh-Hant-TW"]) == .simplifiedChinese)
    check("System language resolves zh-CN to Simplified Chinese",
          AppLanguagePreference.system.resolve(preferredLanguages: ["zh-CN"]) == .simplifiedChinese)
    check("System language keeps English when English is preferred first",
          AppLanguagePreference.system.resolve(preferredLanguages: ["en-US", "zh-Hans"]) == .english)
    check("System language falls back to English for an empty preference list",
          AppLanguagePreference.system.resolve(preferredLanguages: []) == .english)
    check("System language falls back to English for a non-Chinese first language",
          AppLanguagePreference.system.resolve(preferredLanguages: ["de-DE"]) == .english)

    // 2. Explicit overrides ignore the system list.
    check("Explicit English override wins over a Chinese system list",
          AppLanguagePreference.english.resolve(preferredLanguages: ["zh-Hans-CN"]) == .english)
    check("Explicit Simplified Chinese override wins over an English system list",
          AppLanguagePreference.simplifiedChinese.resolve(preferredLanguages: ["en-US"]) == .simplifiedChinese)

    // 3. Persistence round-trip in an isolated suite.
    let suiteName = "com.garnet.tests.app-language-preference"
    UserDefaults.standard.removePersistentDomain(forName: suiteName)
    let defaults = UserDefaults(suiteName: suiteName) ?? .standard
    defer {
        defaults.removeObject(forKey: AppLanguagePreference.userDefaultsKey)
        UserDefaults.standard.removePersistentDomain(forName: suiteName)
    }

    check("Missing stored preference loads as System",
          AppLanguagePreference.load(from: defaults) == .system)

    AppLanguagePreference.simplifiedChinese.save(to: defaults)
    check("Saved Simplified Chinese preference round-trips",
          AppLanguagePreference.load(from: defaults) == .simplifiedChinese)

    AppLanguagePreference.english.save(to: defaults)
    check("Saved English preference round-trips",
          AppLanguagePreference.load(from: defaults) == .english)

    defaults.set("klingon", forKey: AppLanguagePreference.userDefaultsKey)
    check("Unknown stored preference falls back to System",
          AppLanguagePreference.load(from: defaults) == .system)

    defaults.set("", forKey: AppLanguagePreference.userDefaultsKey)
    check("Empty stored preference falls back to System",
          AppLanguagePreference.load(from: defaults) == .system)

    check("UserDefaults key stays stable for upgrade safety",
          AppLanguagePreference.userDefaultsKey == "GarnetAppLanguage")
    check("All preference cases are exposed the same order the picker renders",
          AppLanguagePreference.allCases == [.system, .english, .simplifiedChinese])
}
