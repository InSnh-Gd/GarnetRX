// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// EFI mounting, boot configuration, boot-time display/power flags, and config inspection.
///
/// Every action that rewrites `config.plist` lives here, so a plist mutation never hides inside
/// the Cooling, Display, or Overview pages.
struct OpenCoreAssistantView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var exportStatus: String = ""
    @State private var exportFailed: Bool = false
    @State private var copiedBanner: String?
    @State private var showConfigureDetails = false
    @State private var showModifiedFiles = false
    @State private var showPassedFindings = false
    @State private var showAdvancedDisplay = false
    @State private var showExperimentalPower = false
    @State private var showManualSetup = false

    private static let refWhitePresets = [0, 250, 300, 350, 400, 500]

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        Form {
            efiSection
            bootModeSection
            applySection
            BootKCMigrationSectionView(model: model)
            multiDisplaySection
            bootDisplayFlagsSection
            bootPowerFlagsSection
            restoreSection
            manualSetupSection
        }
        .formStyle(.grouped)
        .onAppear {
            if hasActiveExperimentalPower {
                showExperimentalPower = true
            }
        }
        .onChange(of: model.powerOptions) {
            if hasActiveExperimentalPower {
                showExperimentalPower = true
            }
        }
        .onChange(of: model.selectedOCMode) { copiedBanner = nil }
        .onChange(of: model.selectedAMFIMode) { copiedBanner = nil }
        .onChange(of: model.selectedInstallMode) { copiedBanner = nil }
    }

    private var hasActiveExperimentalPower: Bool {
        model.powerOptions.highRefreshMemorySaving || model.powerOptions.runtimePM
    }

    private var installModeLabel: String {
        model.selectedInstallMode == .bootkc ? L10n.text(.commonFullSIPBootKC, lang) : L10n.text(.commonAuxKC, lang)
    }

    // MARK: - EFI partition

    private var efiSection: some View {
        Section {
            if model.efiPartitions.isEmpty {
                HStack {
                    Text(L10n.text(.ocNoEfiPartitions, lang))
                        .foregroundStyle(.secondary)
                    Spacer()
                    Button {
                        model.refreshEFIPartitions()
                    } label: {
                        Label(L10n.text(.commonRefresh, lang), systemImage: "arrow.clockwise")
                    }
                }
            } else {
                Picker(L10n.text(.ocTargetEFI, lang), selection: $model.selectedEFIDeviceID) {
                    ForEach(model.efiPartitions) { part in
                        Text(part.displayLabel).tag(part.deviceIdentifier)
                    }
                }

                HStack(spacing: 10) {
                    Spacer()
                    Button {
                        model.refreshEFIPartitions()
                    } label: {
                        Label(L10n.text(.commonRefresh, lang), systemImage: "arrow.clockwise")
                    }
                    .disabled(model.isMountingEFI)

                    if let part = model.selectedEFIPartition {
                        if part.isMounted {
                            if let mp = part.mountPoint {
                                Button {
                                    NSWorkspace.shared.open(URL(fileURLWithPath: mp))
                                } label: {
                                    Label(L10n.text(.commonOpenInFinder, lang), systemImage: "folder")
                                }
                            }

                            Button {
                                model.unmountSelectedEFI()
                            } label: {
                                Label(L10n.text(.ocUnmountEFI, lang), systemImage: "eject")
                            }
                            .disabled(model.isMountingEFI)
                        } else {
                            Button {
                                model.mountSelectedEFI()
                            } label: {
                                Label(L10n.text(.ocMountEFI, lang), systemImage: "externaldrive.badge.plus")
                            }
                            .buttonStyle(.borderedProminent)
                            .disabled(model.isMountingEFI)
                        }
                    }
                }
            }

            if let activeURL = model.activeOpenCoreConfigURL {
                LabeledContent(L10n.text(.ocConfigReady, lang)) {
                    Text(activeURL.path)
                        .font(.system(.callout, design: .monospaced))
                        .foregroundStyle(.green)
                        .lineLimit(1)
                        .truncationMode(.middle)
                        .textSelection(.enabled)
                }
            }
            StatusMessage(text: model.efiStatusMessage, failed: model.efiStatusFailed, inProgress: model.isMountingEFI)
        } header: {
            Text(L10n.text(.ocEfiSection, lang))
        }
    }

    // MARK: - Boot mode

    private var bootModeSection: some View {
        Section {
            Picker(L10n.text(.ocBarMode, lang), selection: Binding(
                get: { model.selectedOCMode },
                set: { newValue in
                    model.selectedOCMode = newValue
                    model.markOCModeEditedByUser()
                }
            )) {
                Text(L10n.ocMode(.full, lang)).tag(OpenCoreMode.full)
                Text(L10n.ocMode(.modeSmall, lang)).tag(OpenCoreMode.modeSmall)
            }
            .pickerStyle(.segmented)

            Picker(L10n.text(.ocAmfiMode, lang), selection: Binding(
                get: { model.selectedAMFIMode },
                set: { newValue in
                    model.selectedAMFIMode = newValue
                    model.markAMFIModeEditedByUser()
                }
            )) {
                Text(L10n.amfiMode(.anchor, lang)).tag(OpenCoreAMFIMode.anchor)
                Text(L10n.amfiMode(.legacy, lang)).tag(OpenCoreAMFIMode.legacy)
            }
            .pickerStyle(.segmented)

            if !model.amfiRecommendationNote.isEmpty {
                amfiRecommendationView
            }

            LabeledContent(L10n.text(.ocInstallMode, lang)) {
                HStack(spacing: 8) {
                    Text(installModeLabel)
                    Button(L10n.text(.ocChangeInstallMode, lang)) {
                        model.selectedSection = .install
                    }
                    .controlSize(.small)
                }
            }
            .help(
                model.selectedInstallMode == .bootkc
                    ? L10n.text(.ocBootKCModeNote, lang)
                    : L10n.text(.ocAuxModeNote, lang)
            )

            let showBootKCSelfLockoutWarning = OpenCoreValidator.shouldWarnBootKCSelfLockout(
                installMode: model.selectedInstallMode,
                bundleState: model.installedBundleState,
                sip: model.preflight?.sip
            )

            if showBootKCSelfLockoutWarning {
                GarnetCallout(
                    kind: .warning,
                    title: L10n.text(.ocSelfLockoutTitle, lang),
                    message: L10n.text(.ocSelfLockoutBody, lang)
                )
            }

            if model.selectedInstallMode == .bootkc {
                Toggle(L10n.text(.ocKeepFsUnlocked, lang), isOn: Binding(
                    get: { model.keepFsSipUnlockedInBootKC },
                    set: { newValue in
                        model.keepFsSipUnlockedInBootKC = newValue
                        model.markKeepFsSipEditedByUser()
                    }
                ))
            }

            let sipSummary = model.selectedInstallMode == .bootkc
                ? (model.keepFsSipUnlockedInBootKC ? L10n.text(.ocSipUnlockedTemp, lang) : L10n.text(.ocFullSipEnabled, lang))
                : L10n.text(.ocPartialSip, lang)
            let amfiSummary = model.selectedAMFIMode == .anchor ? L10n.text(.ocAmfiEnabled, lang) : L10n.text(.ocAmfiDisabled, lang)
            LabeledContent(L10n.text(.ocSecurityLabel, lang)) {
                Text(L10n.format(.ocSecuritySummary, lang, sipSummary, amfiSummary))
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.trailing)
            }

            if bootKCRequiresAnchor {
                GarnetCallout(
                    kind: .blocking,
                    title: L10n.text(.ocBootKCNeedsAnchorTitle, lang),
                    message: L10n.text(.ocBootKCNeedsAnchorBody, lang)
                ) {
                    Button(L10n.text(.ocSwitchToAnchor, lang)) {
                        model.selectedAMFIMode = .anchor
                        model.markAMFIModeEditedByUser()
                    }
                    .controlSize(.small)
                }
            }
        } header: {
            Text(L10n.text(.ocBootConfig, lang))
        }
    }

    private var bootKCRequiresAnchor: Bool {
        model.selectedInstallMode == .bootkc && model.selectedAMFIMode == .legacy
    }

    private var configureBlocked: Bool {
        let needsPayloadForConfigure = (model.selectedOCMode == .full || model.selectedInstallMode == .bootkc) && model.payloadURL == nil
        return needsPayloadForConfigure || bootKCRequiresAnchor
    }

    /// Localized headline for the AMFI recommendation; the detailed reason from GarnetCore follows
    /// underneath so no fact is dropped.
    private var amfiRecommendationView: some View {
        let isWarning = amfiRecommendationIsWarning(model.amfiRecommendationNote)
        let headline: String
        if model.selectedAMFIMode == .anchor {
            headline = isWarning ? L10n.text(.ocAmfiRecAnchorAdvisory, lang) : L10n.text(.ocAmfiRecAnchor, lang)
        } else {
            headline = isWarning ? L10n.text(.ocAmfiRecLegacyFallback, lang) : L10n.text(.ocAmfiRecLegacy, lang)
        }
        return VStack(alignment: .leading, spacing: 2) {
            Label(headline, systemImage: isWarning ? "exclamationmark.triangle.fill" : "info.circle")
                .foregroundStyle(isWarning ? Color.orange : (model.selectedAMFIMode == .anchor ? Color.green : Color.secondary))
            Text(model.amfiRecommendationNote)
                .font(.callout)
                .foregroundStyle(.secondary)
                .textSelection(.enabled)
        }
    }

    // shortcut: GarnetCore returns the AMFI recommendation as an English sentence only, so the
    // warning tint still keys off its wording. Replace with a severity field on
    // `OpenCoreValidator.AMFIModeRecommendation` and drop this match once the core exposes one.
    private func amfiRecommendationIsWarning(_ note: String) -> Bool {
        note.contains("older than required")
            || note.contains("missing a valid")
            || note.contains("Advisory:")
    }

    // MARK: - Apply

    private var applySection: some View {
        Section {
            HStack(spacing: 10) {
                Spacer()
                if model.activeOpenCoreConfigURL != nil {
                    Button {
                        pickAndConfigureOpenCore()
                    } label: {
                        Label(L10n.text(.ocChooseOther, lang), systemImage: "doc")
                    }
                    .disabled(configureBlocked)
                }

                Button {
                    applyConfigurationToActiveOrPick()
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil ? L10n.text(.ocApplyToMounted, lang) : L10n.text(.ocConfigureOpenCore, lang),
                        systemImage: "slider.horizontal.3"
                    )
                }
                .buttonStyle(.borderedProminent)
                .disabled(configureBlocked)
            }

            if let res = model.ocConfigureResult {
                GarnetCallout(
                    kind: .info,
                    title: L10n.format(.ocUpdatedConfig, lang, URL(fileURLWithPath: res.configPath).lastPathComponent, L10n.ocMode(res.mode, lang), res.installMode == .bootkc ? L10n.text(.commonFullSIPBootKC, lang) : L10n.text(.commonAuxKC, lang)),
                    systemImage: "checkmark.circle.fill"
                )

                DisclosureGroup(L10n.text(.ocModifiedFiles, lang), isExpanded: $showModifiedFiles) {
                    VStack(alignment: .leading, spacing: 3) {
                        Text(L10n.format(.ocConfigPath, lang, res.configPath))
                        Text(L10n.format(.ocBackupPath, lang, res.backupPath))
                        if let base = res.baselineBackupPath {
                            Text(L10n.format(.ocBaselineBackup, lang, base))
                        }
                        if let kextPath = res.kextInstalledPath {
                            Text(L10n.format(.ocPciBarKext, lang, kextPath))
                        }
                        if let gPath = res.bootKCGarnetInstalledPath {
                            Text(L10n.format(.ocBootKCGarnet, lang, gPath))
                        }
                        if let hPath = res.bootKCHdauInstalledPath {
                            Text(L10n.format(.ocBootKCHdau, lang, hPath))
                        }
                        if let aPath = res.bootKCAccelInstalledPath {
                            Text(L10n.format(.ocBootKCAccel, lang, aPath))
                        }
                        if let sPath = res.smcGarnetInstalledPath {
                            Text(L10n.format(.ocSmcKext, lang, sPath))
                        }
                        if let recPath = res.recoverToolInstalledPath {
                            Text(L10n.format(.ocRecoveryTool, lang, recPath))
                        }
                        if let injPath = res.anchorInjectorInstalledPath {
                            Text(L10n.format(.ocAnchorInjector, lang, injPath))
                        }
                    }
                    .font(.system(.callout, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
                    .padding(.top, 2)
                }
            }

            if let ocErr = model.ocError {
                StatusMessage(text: ocErr, failed: true)
            }

            if let rep = model.ocReport {
                validationReportView(rep)
            }
        } header: {
            Text(L10n.text(.ocApplySection, lang))
        }
    }

    // MARK: - Restore & recovery

    private var restoreSection: some View {
        Section {
            HStack {
                Text(L10n.text(.ocRestoreNote, lang))
                    .foregroundStyle(.secondary)
                Spacer()
                Button(role: .destructive) {
                    pickAndRestoreOpenCore()
                } label: {
                    Label(L10n.text(.ocRestoreOpenCore, lang), systemImage: "arrow.uturn.backward.circle")
                }
            }

            if let rest = model.ocRestoreResult {
                VStack(alignment: .leading, spacing: 4) {
                    GarnetCallout(
                        kind: .info,
                        title: L10n.format(.ocRestoredConfig, lang, URL(fileURLWithPath: rest.configPath).lastPathComponent),
                        systemImage: "arrow.uturn.backward.circle.fill"
                    )
                    Group {
                        if let src = rest.restoredFromBackupPath {
                            Text(L10n.format(.ocRestoredFromBackup, lang, src))
                        } else {
                            Text(L10n.text(.ocStrippedInPlace, lang))
                        }
                        Text(L10n.format(.ocPreRestoreBackup, lang, rest.preRestoreBackupPath))
                        if !rest.removedArtifacts.isEmpty {
                            Text(L10n.format(.ocRemovedArtifacts, lang, rest.removedArtifacts.count))
                        }
                    }
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
                    if !rest.disabledKexts.isEmpty {
                        Label(L10n.format(.ocDisabledKexts, lang, rest.disabledKexts.joined(separator: ", ")), systemImage: "exclamationmark.triangle.fill")
                            .font(.callout)
                            .foregroundStyle(.orange)
                    }
                    if !rest.remainingSecuritySettings.isEmpty {
                        Label(L10n.format(.ocRemainingSecurity, lang, rest.remainingSecuritySettings.joined(separator: ", ")), systemImage: "lock.open")
                            .font(.callout)
                            .foregroundStyle(.orange)
                    }
                }
            }

            DisclosureGroup(L10n.text(.ocWhatChanges, lang), isExpanded: $showConfigureDetails) {
                VStack(alignment: .leading, spacing: 8) {
                    Text(
                        model.selectedInstallMode == .bootkc
                            ? L10n.text(.ocWhatChangesBootKC, lang)
                            : L10n.text(.ocWhatChangesAux, lang)
                    )
                    Text(L10n.text(.ocWatchdogNote, lang))
                    Text(L10n.text(.ocRecoveryToolNote, lang))
                }
                .font(.callout)
                .foregroundStyle(.secondary)
                .textSelection(.enabled)
                .padding(.top, 4)
            }
        } header: {
            Text(L10n.text(.ocRestoreSection, lang))
        }
    }

    // MARK: - Multi-display (writes config.plist immediately)

    private var multiDisplaySection: some View {
        Section {
            Toggle(L10n.text(.ocMultiDisplay, lang), isOn: Binding(
                get: { model.multiDisplayEnabled },
                set: { newValue in
                    toggleMultiDisplayOneClick(enabled: newValue)
                }
            ))

            if let st = model.runtimeStatus {
                LabeledContent(L10n.text(.dispConnectedDisplays, lang)) {
                    Text(st.multiDisplay.summary)
                        .foregroundStyle(multiDisplayBadgeColor(st.multiDisplay.badge))
                }
            }

            if let res = model.multiDisplayToggleResult {
                GarnetCallout(
                    kind: .info,
                    title: L10n.format(.ocMultiDisplayResult, lang, res.enabled ? L10n.text(.commonOn, lang) : L10n.text(.commonOff, lang), URL(fileURLWithPath: res.configPath).lastPathComponent),
                    message: res.removedLegacyTokens.isEmpty
                        ? L10n.format(.ocBackupPath, lang, res.backupPath)
                        : L10n.format(.ocBackupPath, lang, res.backupPath) + "\n" + L10n.format(.ocCleanedBootArgs, lang, res.removedLegacyTokens.joined(separator: " ")),
                    systemImage: "arrow.triangle.2.circlepath.circle.fill"
                )
            }

            if let err = model.multiDisplayToggleError {
                StatusMessage(text: err, failed: true)
            }
        } header: {
            Text(L10n.text(.ocMultiDisplaySection, lang))
        } footer: {
            Text(L10n.text(.ocMultiDisplayNote, lang))
        }
    }

    // MARK: - Boot-time display flags

    private var bootDisplayFlagsSection: some View {
        Section {
            Toggle(L10n.text(.ocHdrEnabled, lang), isOn: Binding(
                get: { model.displayOptions.hdrEnabled },
                set: { newValue in
                    model.displayOptions.hdrEnabled = newValue
                    if newValue && model.displayOptions.linkBpcCap < 10 {
                        model.displayOptions.linkBpcCap = 10
                    }
                    model.markDisplayOptionsEdited()
                }
            ))
            .help(L10n.text(.ocHdrEnabledNote, lang))

            Picker(L10n.text(.ocHdrRefWhiteDefault, lang), selection: Binding(
                get: { model.displayOptions.hdrRefWhiteNits },
                set: { newValue in
                    model.displayOptions.hdrRefWhiteNits = newValue
                    model.markDisplayOptionsEdited()
                }
            )) {
                ForEach(refWhiteChoices, id: \.self) { nits in
                    Text(nits == 0 ? L10n.text(.dispAutoNits, lang) : L10n.format(.dispNits, lang, nits)).tag(nits)
                }
            }
            .pickerStyle(.menu)

            Picker(L10n.text(.ocVrr, lang), selection: Binding(
                get: { model.displayOptions.vrrMode },
                set: { newValue in
                    model.displayOptions.vrrMode = newValue
                    model.markDisplayOptionsEdited()
                }
            )) {
                Text(L10n.text(.ocVrrOff, lang)).tag(0)
                Text(L10n.text(.ocVrrStandby, lang)).tag(1)
                Text(L10n.text(.ocVrrForce, lang)).tag(2)
            }
            .pickerStyle(.segmented)

            DisclosureGroup(L10n.text(.ocAdvancedDisplay, lang), isExpanded: $showAdvancedDisplay) {
                Picker(L10n.text(.ocColorDepth, lang), selection: Binding(
                    get: { model.displayOptions.linkBpcCap },
                    set: { newValue in
                        model.displayOptions.linkBpcCap = newValue
                        if newValue < 10 {
                            model.displayOptions.hdrEnabled = false
                        }
                        model.markDisplayOptionsEdited()
                    }
                )) {
                    Text(L10n.text(.ocDepth8, lang)).tag(8)
                    Text(L10n.text(.ocDepth10, lang)).tag(10)
                    Text(L10n.text(.ocDepth12, lang)).tag(12)
                }
                .pickerStyle(.segmented)

                Toggle(L10n.text(.ocHighRefreshSynth, lang), isOn: Binding(
                    get: { model.displayOptions.highRefreshSynth },
                    set: { newValue in
                        model.displayOptions.highRefreshSynth = newValue
                        model.markDisplayOptionsEdited()
                    }
                ))
                .help(L10n.text(.ocHighRefreshSynthNote, lang))

                Toggle(L10n.text(.ocHidpi, lang), isOn: Binding(
                    get: { model.displayOptions.hidpiScaler },
                    set: { newValue in
                        model.displayOptions.hidpiScaler = newValue
                        model.markDisplayOptionsEdited()
                    }
                ))
                .help(L10n.text(.ocHidpiNote, lang))

                Toggle(L10n.text(.ocUhbr, lang), isOn: Binding(
                    get: { model.displayOptions.dpUhbr },
                    set: { newValue in
                        model.displayOptions.dpUhbr = newValue
                        model.markDisplayOptionsEdited()
                    }
                ))
                .help(L10n.text(.ocUhbrNote, lang))

                Toggle(L10n.text(.ocDpDsc, lang), isOn: Binding(
                    get: { model.displayOptions.dpDsc },
                    set: { newValue in
                        model.displayOptions.dpDsc = newValue
                        model.markDisplayOptionsEdited()
                    }
                ))
                .help(L10n.text(.ocDpDscNote, lang))

                Toggle(L10n.text(.ocHdmiFrl, lang), isOn: Binding(
                    get: { model.displayOptions.hdmiFrlOptIn },
                    set: { newValue in
                        model.displayOptions.hdmiFrlOptIn = newValue
                        model.markDisplayOptionsEdited()
                    }
                ))
                .help(L10n.text(.ocHdmiFrlNote, lang))

                Picker(L10n.text(.ocHdrSliderBridge, lang), selection: Binding(
                    get: { model.displayOptions.hdrSliderMode },
                    set: { newValue in
                        model.displayOptions.hdrSliderMode = newValue
                        model.markDisplayOptionsEdited()
                    }
                )) {
                    Text(L10n.text(.ocHdrSliderOff, lang)).tag(0)
                    Text(L10n.text(.ocHdrSliderAuto, lang)).tag(1)
                    Text(L10n.text(.ocHdrSliderForce, lang)).tag(2)
                }
                .pickerStyle(.segmented)
                .help(L10n.text(.ocHdrSliderNote, lang))
            }

            HStack(spacing: 10) {
                if model.displayOptionsEditedByUser {
                    Label(L10n.text(.ocUnsavedDisplay, lang), systemImage: "pencil.circle")
                        .font(.callout)
                        .foregroundStyle(.orange)
                } else if let res = model.displayOptionsUpdateResult {
                    StatusMessage(text: L10n.format(.ocSavedToConfig, lang, URL(fileURLWithPath: res.configPath).lastPathComponent))
                }
                Spacer()
                Button {
                    applyDisplayOptionsToActiveOrPick()
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil ? L10n.text(.ocSaveDisplaySettings, lang) : L10n.text(.ocSaveDisplaySettingsPick, lang),
                        systemImage: "display.2"
                    )
                }
                .buttonStyle(.borderedProminent)
            }

            if let dispErr = model.displayOptionsUpdateError {
                StatusMessage(text: dispErr, failed: true)
            }
        } header: {
            Text(L10n.text(.ocBootDisplayFlags, lang))
        } footer: {
            Text(L10n.text(.ocBootDisplayFlagsNote, lang))
        }
    }

    /// Preset boot defaults plus the saved value when it is a custom number, so the menu always
    /// shows what config.plist holds.
    private var refWhiteChoices: [Int] {
        var choices = Self.refWhitePresets
        let current = model.displayOptions.hdrRefWhiteNits
        if !choices.contains(current) {
            choices.append(current)
            choices.sort()
        }
        return choices
    }

    // MARK: - Boot-time power flags

    private var bootPowerFlagsSection: some View {
        Section {
            Toggle(L10n.text(.ocGfxOff, lang), isOn: Binding(
                get: { model.powerOptions.idleGpuSleep },
                set: { newValue in
                    model.powerOptions.idleGpuSleep = newValue
                    model.markPowerOptionsEdited()
                }
            ))
            .help(L10n.text(.ocGfxOffNote, lang))

            Toggle(L10n.text(.ocDmub, lang), isOn: Binding(
                get: { model.powerOptions.displayPowerFirmware },
                set: { newValue in
                    model.powerOptions.displayPowerFirmware = newValue
                    if !newValue { model.powerOptions.highRefreshMemorySaving = false }
                    model.markPowerOptionsEdited()
                }
            ))
            .help(L10n.text(.ocDmubNote, lang))

            Toggle(L10n.text(.ocS3, lang), isOn: Binding(
                get: { model.powerOptions.acpiS3Sleep },
                set: { newValue in
                    model.powerOptions.acpiS3Sleep = newValue
                    model.markPowerOptionsEdited()
                }
            ))
            .help(L10n.text(.ocS3Note, lang))

            DisclosureGroup(L10n.text(.ocExperimentalPower, lang), isExpanded: $showExperimentalPower) {
                Toggle(isOn: Binding(
                    get: { model.powerOptions.highRefreshMemorySaving },
                    set: { newValue in
                        model.powerOptions.highRefreshMemorySaving = newValue
                        if newValue { model.powerOptions.displayPowerFirmware = true }
                        model.markPowerOptionsEdited()
                    }
                )) {
                    HStack(spacing: 6) {
                        Text(L10n.text(.ocSubVP, lang))
                        Badge(text: L10n.text(.commonDeprecated, lang), color: .orange)
                    }
                }
                .help(L10n.text(.ocSubVPNote, lang))

                Toggle(L10n.text(.ocRunPM, lang), isOn: Binding(
                    get: { model.powerOptions.runtimePM },
                    set: { newValue in
                        model.powerOptions.runtimePM = newValue
                        model.markPowerOptionsEdited()
                    }
                ))
                .help(L10n.text(.ocRunPMNote, lang))
            }

            HStack(spacing: 10) {
                if model.powerOptionsEditedByUser {
                    Label(L10n.text(.ocUnsavedPower, lang), systemImage: "pencil.circle")
                        .font(.callout)
                        .foregroundStyle(.orange)
                } else if let res = model.powerOptionsUpdateResult {
                    StatusMessage(text: L10n.format(.ocSavedToConfig, lang, URL(fileURLWithPath: res.configPath).lastPathComponent))
                }
                Spacer()
                Button {
                    applyPowerOptionsToActiveOrPick()
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil ? L10n.text(.ocSavePowerSettings, lang) : L10n.text(.ocSavePowerSettingsPick, lang),
                        systemImage: "checkmark.circle.fill"
                    )
                }
                .buttonStyle(.borderedProminent)
            }

            if let powerErr = model.powerOptionsUpdateError {
                StatusMessage(text: powerErr, failed: true)
            }
        } header: {
            Text(L10n.text(.ocBootPowerFlags, lang))
        } footer: {
            Text(L10n.text(.ocBootPowerFlagsNote, lang))
        }
    }

    // MARK: - Manual setup

    private var manualSetupSection: some View {
        Section {
            DisclosureGroup(L10n.text(.ocManualSetup, lang), isExpanded: $showManualSetup) {
                VStack(alignment: .leading, spacing: 12) {
                    FileDropRow(
                        systemImage: "doc.badge.gearshape",
                        message: L10n.text(.ocDropConfig, lang),
                        buttonTitle: L10n.text(.ocInspectReadOnly, lang),
                        onPick: pickConfigPlist,
                        onDropURL: { model.validateOpenCoreConfig(at: $0) }
                    )

                    Divider()

                    HStack {
                        Button {
                            chooseAndExportPCIBarCompat()
                        } label: {
                            Label(L10n.text(.ocExportKext, lang), systemImage: "folder.badge.plus")
                        }
                        .disabled(model.payloadURL == nil)

                        StatusMessage(text: exportStatus, failed: exportFailed)

                        Spacer()

                        if let copiedBanner {
                            StatusMessage(text: copiedBanner)
                        }
                        Button(L10n.text(.ocCopySnippet, lang)) {
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(
                                OpenCoreValidator.sampleConfigSnippet(
                                    mode: model.selectedOCMode,
                                    amfiMode: model.selectedAMFIMode,
                                    installMode: model.selectedInstallMode
                                ),
                                forType: .string
                            )
                            copiedBanner = L10n.format(.ocCopiedSnippet, lang, L10n.ocMode(model.selectedOCMode, lang), installModeLabel)
                        }
                    }

                    ScrollView {
                        Text(
                            OpenCoreValidator.sampleConfigSnippet(
                                mode: model.selectedOCMode,
                                amfiMode: model.selectedAMFIMode,
                                installMode: model.selectedInstallMode
                            )
                        )
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }
                    .frame(height: 140)
                    .padding(6)
                    .background(Color(nsColor: .textBackgroundColor), in: RoundedRectangle(cornerRadius: 6, style: .continuous))

                    Text(L10n.text(.ocRecoveryBootArgs, lang))
                        .fontWeight(.semibold)
                    Text(OpenCoreValidator.emergencyKillSwitchesText())
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        .foregroundStyle(.secondary)
                }
                .padding(.top, 6)
            }
        }
    }

    // MARK: - Validation report

    @ViewBuilder
    private func validationReportView(_ rep: OpenCoreReport) -> some View {
        let issues = rep.findings.filter { $0.severity == .warn || $0.severity == .error }
        let passed = rep.findings.filter { $0.severity == .pass || $0.severity == .info }

        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Label(
                    rep.valid
                        ? L10n.format(.ocValidationMatches, lang, L10n.ocMode(rep.mode, lang), rep.installMode == .bootkc ? L10n.text(.commonFullSIPBootKC, lang) : L10n.text(.commonAuxKC, lang))
                        : L10n.format(.ocValidationIssues, lang, rep.errorCount, rep.warnCount),
                    systemImage: rep.valid ? "checkmark.seal.fill" : "xmark.octagon.fill"
                )
                .foregroundStyle(rep.valid ? Color.green : Color.red)
                .fontWeight(.semibold)
                Spacer()
                Text(URL(fileURLWithPath: rep.configPath).lastPathComponent)
                    .foregroundStyle(.secondary)
            }

            ForEach(issues.indices, id: \.self) { idx in
                findingRow(issues[idx])
            }

            if !passed.isEmpty {
                DisclosureGroup(L10n.format(.ocPassedChecks, lang, passed.count), isExpanded: $showPassedFindings) {
                    VStack(alignment: .leading, spacing: 4) {
                        ForEach(passed.indices, id: \.self) { idx in
                            findingRow(passed[idx])
                        }
                    }
                    .padding(.top, 4)
                }
            }
        }
    }

    @ViewBuilder
    private func findingRow(_ f: OpenCoreFinding) -> some View {
        HStack(alignment: .top, spacing: 6) {
            Badge(text: severityLabel(f.severity), color: severityColor(f.severity))
            VStack(alignment: .leading, spacing: 2) {
                Text(f.keyPath)
                    .font(.system(.callout, design: .monospaced))
                    .fontWeight(.medium)
                Text(f.message)
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            .textSelection(.enabled)
        }
    }

    private func severityLabel(_ severity: FindingSeverity) -> String {
        switch severity {
        case .pass: return L10n.text(.techCheckPass, lang)
        case .info: return L10n.text(.commonInfo, lang)
        case .warn: return L10n.text(.techCheckWarn, lang)
        case .error: return L10n.text(.techCheckFail, lang)
        }
    }

    private func severityColor(_ severity: FindingSeverity) -> Color {
        switch severity {
        case .pass: return .green
        case .info: return .blue
        case .warn: return .orange
        case .error: return .red
        }
    }

    private func multiDisplayBadgeColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Probing", "Sleep", "Unplugged": return .blue
        case "Faulted": return .orange
        default: return .secondary
        }
    }

    // MARK: - Pickers

    private func toggleMultiDisplayOneClick(enabled: Bool) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.setMultiDisplay(enabled, at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = enabled ? L10n.text(.ocMultiDisplayEnablePrompt, lang) : L10n.text(.ocMultiDisplayDisablePrompt, lang)
            panel.message = L10n.text(.commonSelectEFIPrompt, lang)
            if panel.runModal() == .OK, let u = panel.url {
                model.setMultiDisplay(enabled, at: u)
            }
        }
    }

    private func applyConfigurationToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.configureOpenCore(at: active)
        } else {
            pickAndConfigureOpenCore()
        }
    }

    private func applyPowerOptionsToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.applyPowerOptionsOnly(at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = L10n.text(.ocSavePowerSettings, lang)
            panel.message = L10n.text(.commonSelectEFIPrompt, lang)
            if panel.runModal() == .OK, let u = panel.url {
                model.applyPowerOptionsOnly(at: u)
            }
        }
    }

    private func applyDisplayOptionsToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL {
            model.applyDisplayOptionsOnly(at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = L10n.text(.ocSaveDisplaySettings, lang)
            panel.message = L10n.text(.commonSelectEFIPrompt, lang)
            if panel.runModal() == .OK, let u = panel.url {
                model.applyDisplayOptionsOnly(at: u)
            }
        }
    }

    private func pickAndConfigureOpenCore() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = L10n.text(.ocPromptConfigure, lang)
        panel.message = L10n.text(.commonSelectEFIPrompt, lang)
        if panel.runModal() == .OK, let u = panel.url {
            model.configureOpenCore(at: u)
        }
    }

    private func pickAndRestoreOpenCore() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = L10n.text(.ocPromptRestore, lang)
        panel.message = L10n.text(.ocRestorePickMessage, lang)
        if panel.runModal() == .OK, let u = panel.url {
            model.restoreOpenCore(at: u)
        }
    }

    private func chooseAndExportPCIBarCompat() {
        guard let pURL = model.payloadURL else { return }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = L10n.text(.ocPromptExportHere, lang)
        panel.message = L10n.text(.ocKextExportMessage, lang)
        if panel.runModal() == .OK, let dstDir = panel.url {
            do {
                let dst = try SystemDiskInstaller.exportPCIBarCompat(fromPayload: pURL, toDestination: dstDir)
                exportFailed = false
                exportStatus = L10n.format(.ocKextExported, lang, dst.path)
            } catch {
                exportFailed = true
                exportStatus = L10n.format(.ocKextExportFailed, lang, "\(error)")
            }
        }
    }

    private func pickConfigPlist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [UTType.propertyList]
        panel.prompt = L10n.text(.ocPromptInspect, lang)
        if panel.runModal() == .OK, let u = panel.url {
            model.validateOpenCoreConfig(at: u)
        }
    }
}
