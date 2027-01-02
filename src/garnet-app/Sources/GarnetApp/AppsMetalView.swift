// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Per-app performance profiles, the Metal exclusion list, and shader cache management.
struct AppsMetalView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var pendingDeleteProfile: AppPerformanceProfile?
    @State private var showClearDenylistConfirm = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        Form {
            addAppSection
            profilesSection
            denylistSection
            CacheManagementSectionView(model: model)
        }
        .formStyle(.grouped)
        .confirmationDialog(
            L10n.format(.appsDeleteTitle, lang, pendingDeleteProfile?.displayName ?? ""),
            isPresented: Binding(
                get: { pendingDeleteProfile != nil },
                set: { if !$0 { pendingDeleteProfile = nil } }
            ),
            titleVisibility: .visible
        ) {
            if let target = pendingDeleteProfile {
                Button(L10n.text(.appsDeleteProfileConfirm, lang), role: .destructive) {
                    pendingDeleteProfile = nil
                    model.removeAppPerformanceProfile(target)
                }
            }
            Button(L10n.text(.commonCancel, lang), role: .cancel) {
                pendingDeleteProfile = nil
            }
        } message: {
            if let target = pendingDeleteProfile {
                Text(L10n.format(.appsDeleteMessage, lang, target.displayName, target.id))
            }
        }
        .confirmationDialog(
            model.denylistEntries.count == 1
                ? L10n.text(.appsClearDenylistTitleOne, lang)
                : L10n.format(.appsClearDenylistTitleMany, lang, model.denylistEntries.count),
            isPresented: $showClearDenylistConfirm,
            titleVisibility: .visible
        ) {
            Button(L10n.text(.appsClearDenylistConfirm, lang), role: .destructive) {
                model.clearDenylist()
            }
            Button(L10n.text(.commonCancel, lang), role: .cancel) {}
        }
    }

    // MARK: - Add app

    private var addAppSection: some View {
        Section {
            FileDropRow(
                systemImage: "app.badge.checkmark",
                message: L10n.text(.appsDropMessage, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                manualEntry: FileDropManualEntry(
                    buttonTitle: L10n.text(.commonEnterManually, lang),
                    placeholder: L10n.text(.appsBundleField, lang),
                    addTitle: L10n.text(.appsAddAppButton, lang),
                    onAdd: { model.addAppPerformanceProfile(target: $0) }
                ),
                onPick: pickAppOrExecutable,
                onDropURL: { model.addAppPerformanceProfile(at: $0) }
            )
            .help(L10n.text(.appsAddAppNote, lang))

            StatusMessage(text: model.appProfileMessage, failed: model.appProfileFailed)
        } header: {
            Text(L10n.text(.appsAddApp, lang))
        }
    }

    // MARK: - Profiles

    private var profilesSection: some View {
        Section {
            if model.appProfiles.isEmpty {
                Text(L10n.text(.appsNoProfiles, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(model.appProfiles) { profile in
                    AppTuningProfileRow(
                        profile: profile,
                        lang: lang,
                        disabled: model.isBusy,
                        onUpdate: { model.updateAppPerformanceProfile($0) },
                        onLaunch: { model.launchAppPerformanceProfile(profile) },
                        onRequestDelete: { pendingDeleteProfile = profile }
                    )
                }
            }
        } header: {
            Text(L10n.text(.appsProfiles, lang))
        }
    }

    // MARK: - Metal exclusions

    private var denylistSection: some View {
        Section {
            FileDropRow(
                systemImage: "app.dashed",
                message: L10n.text(.appsDenylistDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                manualEntry: FileDropManualEntry(
                    buttonTitle: L10n.text(.commonEnterManually, lang),
                    placeholder: L10n.text(.appsProcessField, lang),
                    addTitle: L10n.text(.appsAddProcess, lang),
                    onAdd: { model.addDenylistProc($0) }
                ),
                onPick: pickAppToDenylist,
                onDropURL: { model.addDenylistApp(at: $0) }
            )
            .help(L10n.text(.appsDenylistNote, lang))

            if model.denylistEntries.isEmpty {
                Text(L10n.text(.appsNoExcluded, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(model.denylistEntries) { entry in
                    HStack {
                        Text(entry.rawLine)
                            .font(.system(.body, design: .monospaced))
                            .textSelection(.enabled)
                        Spacer()
                        Button(L10n.text(.appsRemoveEntry, lang), role: .destructive) {
                            model.removeDenylistEntry(entry)
                        }
                        .buttonStyle(.borderless)
                        .disabled(model.isBusy)
                    }
                }
            }

            HStack {
                Spacer()
                Button(L10n.text(.appsClearAll, lang), role: .destructive) {
                    showClearDenylistConfirm = true
                }
                .disabled(model.isBusy || model.denylistEntries.isEmpty)
            }
        } header: {
            Text(L10n.text(.appsDenylist, lang))
        }
    }

    private func pickAppOrExecutable() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = L10n.text(.appsAddAppButton, lang)
        if panel.runModal() == .OK, let url = panel.url {
            model.addAppPerformanceProfile(at: url)
        }
    }

    private func pickAppToDenylist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle]
        panel.prompt = L10n.text(.appsExcludeApp, lang)
        if panel.runModal() == .OK, let u = panel.url {
            model.addDenylistApp(at: u)
        }
    }
}

private struct AppTuningProfileRow: View {
    let profile: AppPerformanceProfile
    let lang: ResolvedAppLanguage
    let disabled: Bool
    let onUpdate: (AppPerformanceProfile) -> Void
    let onLaunch: () -> Void
    let onRequestDelete: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(profile.displayName)
                        .fontWeight(.medium)
                    Text(profile.id)
                        .font(.system(.callout, design: .monospaced))
                        .foregroundStyle(.secondary)
                    if let path = profile.appPath, !path.isEmpty {
                        Text(path)
                            .font(.callout)
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }
                }
                Spacer()
                Button(L10n.text(.appsDeleteProfile, lang), role: .destructive) {
                    onRequestDelete()
                }
                .buttonStyle(.borderless)
                .disabled(disabled)

                Button {
                    onLaunch()
                } label: {
                    Label(L10n.text(.appsLaunch, lang), systemImage: "play.fill")
                }
                .buttonStyle(.borderedProminent)
                .disabled(disabled)
            }

            Toggle(L10n.text(.appsAsyncPso, lang), isOn: Binding(
                get: { profile.asyncPSO },
                set: { next in
                    var updated = profile
                    updated.asyncPSO = next
                    onUpdate(updated)
                }
            ))
            .disabled(disabled)
            .help(L10n.text(.appsAsyncPsoNote, lang))

            HStack(spacing: 16) {
                Toggle(isOn: Binding(
                    get: { profile.experimentalAFMF },
                    set: { next in
                        var updated = profile
                        updated.experimentalAFMF = next
                        onUpdate(updated)
                    }
                )) {
                    HStack(spacing: 6) {
                        Text(L10n.text(.appsAfmf, lang))
                        Badge(text: L10n.text(.commonExperimental, lang), color: .orange)
                    }
                }
                .disabled(disabled)
                .help(L10n.text(.appsAfmfNote, lang))

                Toggle(L10n.text(.appsAdaptiveGuard, lang), isOn: Binding(
                    get: { profile.afmfStrict },
                    set: { next in
                        var updated = profile
                        updated.afmfStrict = next
                        onUpdate(updated)
                    }
                ))
                .disabled(disabled || !profile.experimentalAFMF)
                .help(L10n.text(.appsAdaptiveGuardNote, lang))
            }

            HStack(spacing: 16) {
                Toggle(L10n.text(.appsGameMode, lang), isOn: Binding(
                    get: { profile.gameMode == true },
                    set: { next in
                        var updated = profile
                        updated.gameMode = next ? true : nil
                        onUpdate(updated)
                    }
                ))
                .disabled(disabled)
                .help(L10n.text(.appsGameModeNote, lang))

                Toggle(L10n.text(.appsMpsFP32Exact, lang), isOn: Binding(
                    get: { profile.mpsFP32Exact },
                    set: { next in
                        var updated = profile
                        updated.mpsFP32Exact = next
                        onUpdate(updated)
                    }
                ))
                .disabled(disabled)
                .help(L10n.text(.appsMpsFP32ExactNote, lang))

                Picker(L10n.text(.appsFrameRateCap, lang), selection: Binding<Int>(
                    get: { AppColdCacheConfig.normalizeFpsCap(profile.fpsCap) ?? 0 },
                    set: { next in
                        var updated = profile
                        updated.fpsCap = next > 0 ? next : nil
                        onUpdate(updated)
                    }
                )) {
                    Text(L10n.text(.appsUnlimited, lang)).tag(0)
                    ForEach(fpsCapOptions(current: profile.fpsCap), id: \.self) { cap in
                        Text(L10n.format(.appsFpsOption, lang, cap)).tag(cap)
                    }
                }
                .frame(maxWidth: 230)
                .disabled(disabled)
                .help(L10n.text(.appsFrameRateCapNote, lang))
            }

            HStack(spacing: 16) {
                Picker(L10n.text(.appsSmuProfile, lang), selection: Binding<String>(
                    get: { profile.smuProfileName ?? "" },
                    set: { next in
                        var updated = profile
                        updated.smuProfileName = next.isEmpty ? nil : next
                        onUpdate(updated)
                    }
                )) {
                    Text(L10n.text(.commonNone, lang)).tag("")
                    ForEach(smuProfileChoices(current: profile.smuProfileName), id: \.self) { name in
                        Text(name).tag(name)
                    }
                }
                .frame(maxWidth: 260)
                .disabled(disabled)
                .help(L10n.text(.appsSmuProfileNote, lang))
            }

            DisclosureGroup(L10n.text(.appsTroubleshooting, lang)) {
                VStack(alignment: .leading, spacing: 6) {
                    Toggle(L10n.text(.appsDisableAsyncPrewarm, lang), isOn: Binding(
                        get: { profile.disableAsyncPrewarm },
                        set: { next in
                            var updated = profile
                            updated.disableAsyncPrewarm = next
                            onUpdate(updated)
                        }
                    ))
                    Toggle(L10n.text(.appsDisableGpl, lang), isOn: Binding(
                        get: { profile.disableGPL },
                        set: { next in
                            var updated = profile
                            updated.disableGPL = next
                            onUpdate(updated)
                        }
                    ))
                    Toggle(L10n.text(.appsDisableDiskCache, lang), isOn: Binding(
                        get: { profile.disableDiskCache },
                        set: { next in
                            var updated = profile
                            updated.disableDiskCache = next
                            onUpdate(updated)
                        }
                    ))
                }
                .padding(.top, 4)
                .disabled(disabled)
            }
        }
        .padding(.vertical, 4)
    }

    private func fpsCapOptions(current: Int?) -> [Int] {
        var presets = [30, 60, 90, 120, 144, 160, 240]
        if let cap = AppColdCacheConfig.normalizeFpsCap(current), !presets.contains(cap) {
            presets.append(cap)
            presets.sort()
        }
        return presets
    }

    private func smuProfileChoices(current: String?) -> [String] {
        var choices = GarnetControlXPCClient.builtInProfileNames
        if let cur = current, !cur.isEmpty, !choices.contains(cur) {
            choices.append(cur)
        }
        return choices
    }
}
