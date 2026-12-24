// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Per-app performance profiles, the Metal denylist, and shader cache management.
struct AppsMetalView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualTarget: String = ""
    @State private var manualProcName: String = ""
    @State private var pendingDeleteProfile: AppPerformanceProfile?
    @State private var showClearDenylistConfirm = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            PageHeader(
                title: L10n.text(.appsTitle, lang),
                subtitle: L10n.text(.appsSubtitle, lang)
            ) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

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
                    Button(L10n.text(.appsDeleteProfile, lang), role: .destructive) {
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
    }

    // MARK: - Add app

    private var addAppSection: some View {
        Section {
            Text(L10n.text(.appsAddAppNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            FileDropRow(
                systemImage: "speedometer",
                message: L10n.text(.appsDropMessage, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                onPick: pickAppOrExecutable,
                onDropURL: { model.addAppPerformanceProfile(at: $0) }
            )

            HStack {
                TextField(L10n.text(.appsBundleField, lang), text: $manualTarget)
                    .textFieldStyle(.roundedBorder)
                Button(L10n.text(.appsAddAppButton, lang)) {
                    let value = manualTarget
                    manualTarget = ""
                    model.addAppPerformanceProfile(target: value)
                }
                .disabled(model.isBusy || manualTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }

            if !model.appProfileMessage.isEmpty {
                Text(model.appProfileMessage)
                    .font(.caption)
                    .foregroundColor(model.appProfileFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        } header: {
            Text(L10n.text(.appsAddApp, lang))
        }
    }

    // MARK: - Profiles

    private var profilesSection: some View {
        Section {
            if model.appProfiles.isEmpty {
                Text(L10n.text(.appsNoProfiles, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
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

    // MARK: - Metal denylist

    private var denylistSection: some View {
        Section {
            Text(L10n.text(.appsDenylistNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            FileDropRow(
                systemImage: "app.dashed",
                message: L10n.text(.appsDenylistDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                onPick: pickAppToDenylist,
                onDropURL: { model.addDenylistApp(at: $0) }
            )

            HStack {
                TextField(L10n.text(.appsProcessField, lang), text: $manualProcName)
                    .textFieldStyle(.roundedBorder)
                Button(L10n.text(.appsAddProcess, lang)) {
                    let value = manualProcName
                    manualProcName = ""
                    model.addDenylistProc(value)
                }
                .disabled(model.isBusy || manualProcName.trimmingCharacters(in: .whitespaces).isEmpty)

                Button(L10n.text(.appsClearAll, lang), role: .destructive) {
                    showClearDenylistConfirm = true
                }
                .disabled(model.isBusy || model.denylistEntries.isEmpty)
            }

            if model.denylistEntries.isEmpty {
                Text(L10n.text(.appsNoExcluded, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                ForEach(model.denylistEntries) { entry in
                    HStack {
                        Text(entry.rawLine)
                            .font(.system(.caption, design: .monospaced))
                        Spacer()
                        Button(L10n.text(.appsRemoveEntry, lang)) {
                            model.removeDenylistEntry(entry)
                        }
                        .buttonStyle(.borderless)
                        .disabled(model.isBusy)
                    }
                }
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
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                    if let path = profile.appPath, !path.isEmpty {
                        Text(path)
                            .font(.caption)
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }
                }
                Spacer()
                Button {
                    onLaunch()
                } label: {
                    Label(L10n.text(.appsLaunch, lang), systemImage: "play.fill")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                .disabled(disabled)

                Button(L10n.text(.appsDeleteProfile, lang), role: .destructive) {
                    onRequestDelete()
                }
                .buttonStyle(.borderless)
                .controlSize(.small)
                .disabled(disabled)
            }

            VStack(alignment: .leading, spacing: 2) {
                Toggle(L10n.text(.appsAsyncPso, lang), isOn: Binding(
                    get: { profile.asyncPSO },
                    set: { next in
                        var updated = profile
                        updated.asyncPSO = next
                        onUpdate(updated)
                    }
                ))
                .disabled(disabled)
                Text(L10n.text(.appsAsyncPsoNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 4) {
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

                    Toggle(L10n.text(.appsAdaptiveGuard, lang), isOn: Binding(
                        get: { profile.afmfStrict },
                        set: { next in
                            var updated = profile
                            updated.afmfStrict = next
                            onUpdate(updated)
                        }
                    ))
                    .disabled(disabled || !profile.experimentalAFMF)
                }
                Text(L10n.text(.appsAfmfNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 4) {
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
                }
                Text(L10n.text(.appsGameModeNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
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
                .font(.caption)
                .padding(.top, 4)
                .disabled(disabled)
            }
            .font(.caption)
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
}
