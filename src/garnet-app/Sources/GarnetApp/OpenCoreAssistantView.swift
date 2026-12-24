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

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            PageHeader(
                title: L10n.text(.ocTitle, lang),
                subtitle: L10n.text(.ocSubtitle, lang)
            ) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

            Form {
                efiSection
                bootConfigSection
                BootKCMigrationSectionView(model: model)
                bootDisplayFlagsSection
                bootPowerFlagsSection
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
    }

    private var hasActiveExperimentalPower: Bool {
        model.powerOptions.highRefreshMemorySaving || model.powerOptions.runtimePM
    }

    // MARK: - EFI partition

    private var efiSection: some View {
        Section {
            if model.efiPartitions.isEmpty {
                HStack {
                    Text(L10n.text(.ocNoEfiPartitions, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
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
                    if let part = model.selectedEFIPartition {
                        if part.isMounted {
                            Button {
                                model.unmountSelectedEFI()
                            } label: {
                                Label(L10n.text(.ocUnmountEFI, lang), systemImage: "eject")
                            }
                            .disabled(model.isMountingEFI)

                            if let mp = part.mountPoint {
                                Button {
                                    NSWorkspace.shared.open(URL(fileURLWithPath: mp))
                                } label: {
                                    Label(L10n.text(.commonOpenInFinder, lang), systemImage: "folder")
                                }
                            }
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

                    Button {
                        model.refreshEFIPartitions()
                    } label: {
                        Label(L10n.text(.commonRefresh, lang), systemImage: "arrow.clockwise")
                    }
                    .disabled(model.isMountingEFI)

                    Spacer()
                }
            }

            if let activeURL = model.activeOpenCoreConfigURL {
                Label(L10n.format(.ocConfigReady, lang, activeURL.path), systemImage: "checkmark.circle.fill")
                    .font(.caption)
                    .foregroundColor(.green)
            }
            if !model.efiStatusMessage.isEmpty {
                Text(model.efiStatusMessage)
                    .font(.caption)
                    .foregroundColor(model.efiStatusFailed ? .red : .secondary)
            }
        } header: {
            Text(L10n.text(.ocEfiSection, lang))
        }
    }

    // MARK: - Boot configuration

    private var bootConfigSection: some View {
        Section {
            Picker(L10n.text(.ocBarMode, lang), selection: Binding(
                get: { model.selectedOCMode },
                set: { newValue in
                    model.selectedOCMode = newValue
                    model.markOCModeEditedByUser()
                }
            )) {
                Text(OpenCoreMode.full.displayName).tag(OpenCoreMode.full)
                Text(OpenCoreMode.modeSmall.displayName).tag(OpenCoreMode.modeSmall)
            }
            .pickerStyle(.segmented)

            Picker(L10n.text(.ocAmfiMode, lang), selection: Binding(
                get: { model.selectedAMFIMode },
                set: { newValue in
                    model.selectedAMFIMode = newValue
                    model.markAMFIModeEditedByUser()
                }
            )) {
                Text(OpenCoreAMFIMode.anchor.displayName).tag(OpenCoreAMFIMode.anchor)
                Text(OpenCoreAMFIMode.legacy.displayName).tag(OpenCoreAMFIMode.legacy)
            }
            .pickerStyle(.segmented)

            if !model.amfiRecommendationNote.isEmpty {
                let noteIsWarning = model.amfiRecommendationNote.contains("older than required")
                    || model.amfiRecommendationNote.contains("missing a valid")
                    || model.amfiRecommendationNote.contains("Advisory:")
                Text(model.amfiRecommendationNote)
                    .font(.caption)
                    .foregroundColor(noteIsWarning ? .orange : (model.selectedAMFIMode == .anchor ? .green : .secondary))
            }

            Picker(L10n.text(.ocInstallMode, lang), selection: Binding(
                get: { model.selectedInstallMode },
                set: { model.setInstallModeByUser($0) }
            )) {
                Text(L10n.text(.commonAuxKC, lang)).tag(OpenCoreInstallMode.auxkc)
                Text(L10n.text(.commonFullSIPBootKC, lang)).tag(OpenCoreInstallMode.bootkc)
            }
            .pickerStyle(.segmented)

            Text(
                model.selectedInstallMode == .bootkc
                    ? L10n.text(.ocBootKCModeNote, lang)
                    : L10n.text(.ocAuxModeNote, lang)
            )
            .font(.caption)
            .foregroundColor(.secondary)

            let showBootKCSelfLockoutWarning = OpenCoreValidator.shouldWarnBootKCSelfLockout(
                installMode: model.selectedInstallMode,
                bundleState: model.installedBundleState,
                sip: model.preflight?.sip
            )

            if showBootKCSelfLockoutWarning {
                VStack(alignment: .leading, spacing: 4) {
                    Label(L10n.text(.ocSelfLockoutTitle, lang), systemImage: "exclamationmark.triangle.fill")
                        .font(.caption).bold()
                        .foregroundColor(.orange)
                    Text(L10n.text(.ocSelfLockoutBody, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
                .padding(8)
                .background(Color.orange.opacity(0.1))
                .cornerRadius(6)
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
            Text(L10n.format(.ocSecuritySummary, lang, sipSummary, amfiSummary))
                .font(.caption)
                .foregroundColor(.secondary)

            let bootKCRequiresAnchor = (model.selectedInstallMode == .bootkc && model.selectedAMFIMode == .legacy)
            let needsPayloadForConfigure = (model.selectedOCMode == .full || model.selectedInstallMode == .bootkc) && model.payloadURL == nil
            let configureBlocked = needsPayloadForConfigure || bootKCRequiresAnchor

            if bootKCRequiresAnchor {
                VStack(alignment: .leading, spacing: 6) {
                    Label(L10n.text(.ocBootKCNeedsAnchorTitle, lang), systemImage: "xmark.octagon.fill")
                        .font(.caption).bold()
                        .foregroundColor(.red)
                    Text(L10n.text(.ocBootKCNeedsAnchorBody, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Button(L10n.text(.ocSwitchToAnchor, lang)) {
                        model.selectedAMFIMode = .anchor
                        model.markAMFIModeEditedByUser()
                    }
                    .controlSize(.small)
                }
                .padding(8)
                .background(Color.red.opacity(0.1))
                .cornerRadius(6)
            }

            HStack(spacing: 10) {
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

                if model.activeOpenCoreConfigURL != nil {
                    Button {
                        pickAndConfigureOpenCore()
                    } label: {
                        Label(L10n.text(.ocChooseOther, lang), systemImage: "doc")
                    }
                    .disabled(configureBlocked)
                }

                Spacer()

                Button(role: .destructive) {
                    pickAndRestoreOpenCore()
                } label: {
                    Label(L10n.text(.ocRestoreOpenCore, lang), systemImage: "arrow.uturn.backward.circle")
                }
            }

            if let res = model.ocConfigureResult {
                VStack(alignment: .leading, spacing: 6) {
                    Label(
                        L10n.format(.ocUpdatedConfig, lang, URL(fileURLWithPath: res.configPath).lastPathComponent, res.mode.displayName, res.installMode == .bootkc ? L10n.text(.commonFullSIPBootKC, lang) : L10n.text(.commonAuxKC, lang)),
                        systemImage: "checkmark.circle.fill"
                    )
                    .font(.caption)
                    .foregroundColor(.green)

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
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                        .textSelection(.enabled)
                        .padding(.top, 2)
                    }
                    .font(.caption)
                }
            }

            if let rest = model.ocRestoreResult {
                VStack(alignment: .leading, spacing: 4) {
                    Label(
                        L10n.format(.ocRestoredConfig, lang, URL(fileURLWithPath: rest.configPath).lastPathComponent),
                        systemImage: "arrow.uturn.backward.circle.fill"
                    )
                    .font(.caption)
                    .foregroundColor(.green)
                    if let src = rest.restoredFromBackupPath {
                        Text(L10n.format(.ocRestoredFromBackup, lang, src))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        Text(L10n.text(.ocStrippedInPlace, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    Text(L10n.format(.ocPreRestoreBackup, lang, rest.preRestoreBackupPath))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    if !rest.disabledKexts.isEmpty {
                        Text(L10n.format(.ocDisabledKexts, lang, rest.disabledKexts.joined(separator: ", ")))
                            .font(.caption)
                            .foregroundColor(.orange)
                    }
                    if !rest.removedArtifacts.isEmpty {
                        Text(L10n.format(.ocRemovedArtifacts, lang, rest.removedArtifacts.count))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
            }

            if let ocErr = model.ocError {
                Text(ocErr)
                    .font(.caption)
                    .foregroundColor(.red)
            }

            if let rep = model.ocReport {
                validationReportView(rep)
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
                .font(.caption)
                .foregroundColor(.secondary)
                .padding(.top, 4)
            }
            .font(.caption)
        } header: {
            Text(L10n.text(.ocBootConfig, lang))
        }
    }

    // MARK: - Boot-time display flags

    private var bootDisplayFlagsSection: some View {
        Section {
            Text(L10n.text(.ocBootDisplayFlagsNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            VStack(alignment: .leading, spacing: 4) {
                Toggle(L10n.text(.ocMultiDisplay, lang), isOn: Binding(
                    get: { model.multiDisplayEnabled },
                    set: { newValue in
                        toggleMultiDisplayOneClick(enabled: newValue)
                    }
                ))
                Text(L10n.text(.ocMultiDisplayNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if let st = model.runtimeStatus {
                LabeledContent(L10n.text(.dispConnectedDisplays, lang)) {
                    Text(st.multiDisplay.summary)
                        .font(.caption)
                        .foregroundColor(multiDisplayBadgeColor(st.multiDisplay.badge))
                }
            }

            if let res = model.multiDisplayToggleResult {
                VStack(alignment: .leading, spacing: 4) {
                    Label(
                        L10n.format(.ocMultiDisplayResult, lang, res.enabled ? L10n.text(.commonOn, lang) : L10n.text(.commonOff, lang), URL(fileURLWithPath: res.configPath).lastPathComponent),
                        systemImage: "arrow.triangle.2.circlepath.circle.fill"
                    )
                    .font(.caption)
                    .foregroundColor(.orange)
                    Text(L10n.format(.ocBackupPath, lang, res.backupPath))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    if !res.removedLegacyTokens.isEmpty {
                        Text(L10n.format(.ocCleanedBootArgs, lang, res.removedLegacyTokens.joined(separator: " ")))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
                .padding(8)
                .background(Color.orange.opacity(0.10))
                .cornerRadius(6)
            }

            if let err = model.multiDisplayToggleError {
                Text(err)
                    .font(.caption)
                    .foregroundColor(.red)
            }

            Divider()

            VStack(alignment: .leading, spacing: 2) {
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
                Text(L10n.text(.ocHdrEnabledNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 6) {
                HStack {
                    Text(L10n.text(.ocHdrRefWhiteDefault, lang))
                    Spacer()
                    Text(model.displayOptions.hdrRefWhiteNits == 0
                         ? L10n.text(.dispAutoNits, lang)
                         : L10n.format(.dispNits, lang, model.displayOptions.hdrRefWhiteNits))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                HStack(spacing: 6) {
                    ForEach([0, 250, 300, 350, 400, 500], id: \.self) { preset in
                        Button(preset == 0 ? L10n.text(.dispAutoShort, lang) : "\(preset)") {
                            model.displayOptions.hdrRefWhiteNits = preset
                            model.markDisplayOptionsEdited()
                        }
                        .buttonStyle(.bordered)
                        .tint(model.displayOptions.hdrRefWhiteNits == preset ? .accentColor : .secondary)
                        .controlSize(.small)
                    }
                    Spacer()
                }

                Text(L10n.text(.dispBootFlagsNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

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
                VStack(alignment: .leading, spacing: 10) {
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

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(L10n.text(.ocHighRefreshSynth, lang), isOn: Binding(
                            get: { model.displayOptions.highRefreshSynth },
                            set: { newValue in
                                model.displayOptions.highRefreshSynth = newValue
                                model.markDisplayOptionsEdited()
                            }
                        ))
                        Text(L10n.text(.ocHighRefreshSynthNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(L10n.text(.ocHidpi, lang), isOn: Binding(
                            get: { model.displayOptions.hidpiScaler },
                            set: { newValue in
                                model.displayOptions.hidpiScaler = newValue
                                model.markDisplayOptionsEdited()
                            }
                        ))
                        Text(L10n.text(.ocHidpiNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(L10n.text(.ocUhbr, lang), isOn: Binding(
                            get: { model.displayOptions.dpUhbr },
                            set: { newValue in
                                model.displayOptions.dpUhbr = newValue
                                model.markDisplayOptionsEdited()
                            }
                        ))
                        Text(L10n.text(.ocUhbrNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(L10n.text(.ocHdmiFrl, lang), isOn: Binding(
                            get: { model.displayOptions.hdmiFrlOptIn },
                            set: { newValue in
                                model.displayOptions.hdmiFrlOptIn = newValue
                                model.markDisplayOptionsEdited()
                            }
                        ))
                        Text(L10n.text(.ocHdmiFrlNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 4) {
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
                        Text(L10n.text(.ocHdrSliderNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
                .padding(.top, 6)
            }

            HStack(spacing: 10) {
                Button {
                    applyDisplayOptionsToActiveOrPick()
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil ? L10n.text(.ocSaveDisplaySettings, lang) : L10n.text(.ocSaveDisplaySettingsPick, lang),
                        systemImage: "display.2"
                    )
                }
                .buttonStyle(.borderedProminent)

                if model.displayOptionsEditedByUser {
                    Text(L10n.text(.ocUnsavedDisplay, lang))
                        .font(.caption)
                        .foregroundColor(.orange)
                } else if let res = model.displayOptionsUpdateResult {
                    Text(L10n.format(.ocSavedToConfig, lang, URL(fileURLWithPath: res.configPath).lastPathComponent))
                        .font(.caption)
                        .foregroundColor(.green)
                }
                Spacer()
            }

            if let dispErr = model.displayOptionsUpdateError {
                Text(dispErr)
                    .font(.caption)
                    .foregroundColor(.red)
            }

            Text(L10n.text(.ocDisplayFooter, lang))
                .font(.caption)
                .foregroundColor(.secondary)
        } header: {
            Text(L10n.text(.ocBootDisplayFlags, lang))
        }
    }

    // MARK: - Boot-time power flags

    private var bootPowerFlagsSection: some View {
        Section {
            Text(L10n.text(.ocBootPowerFlagsNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            VStack(alignment: .leading, spacing: 2) {
                Toggle(L10n.text(.ocGfxOff, lang), isOn: Binding(
                    get: { model.powerOptions.idleGpuSleep },
                    set: { newValue in
                        model.powerOptions.idleGpuSleep = newValue
                        model.markPowerOptionsEdited()
                    }
                ))
                Text(L10n.text(.ocGfxOffNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 2) {
                Toggle(L10n.text(.ocDmub, lang), isOn: Binding(
                    get: { model.powerOptions.displayPowerFirmware },
                    set: { newValue in
                        model.powerOptions.displayPowerFirmware = newValue
                        if !newValue { model.powerOptions.highRefreshMemorySaving = false }
                        model.markPowerOptionsEdited()
                    }
                ))
                Text(L10n.text(.ocDmubNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 2) {
                Toggle(L10n.text(.ocS3, lang), isOn: Binding(
                    get: { model.powerOptions.acpiS3Sleep },
                    set: { newValue in
                        model.powerOptions.acpiS3Sleep = newValue
                        model.markPowerOptionsEdited()
                    }
                ))
                Text(L10n.text(.ocS3Note, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            DisclosureGroup(L10n.text(.ocExperimentalPower, lang), isExpanded: $showExperimentalPower) {
                VStack(alignment: .leading, spacing: 10) {
                    VStack(alignment: .leading, spacing: 2) {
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
                        Text(L10n.text(.ocSubVPNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(L10n.text(.ocRunPM, lang), isOn: Binding(
                            get: { model.powerOptions.runtimePM },
                            set: { newValue in
                                model.powerOptions.runtimePM = newValue
                                model.markPowerOptionsEdited()
                            }
                        ))
                        Text(L10n.text(.ocRunPMNote, lang))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
                .padding(.top, 6)
            }

            HStack(spacing: 10) {
                Button {
                    applyPowerOptionsToActiveOrPick()
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil ? L10n.text(.ocSavePowerSettings, lang) : L10n.text(.ocSavePowerSettingsPick, lang),
                        systemImage: "checkmark.circle.fill"
                    )
                }
                .buttonStyle(.borderedProminent)

                if model.powerOptionsEditedByUser {
                    Text(L10n.text(.ocUnsavedPower, lang))
                        .font(.caption)
                        .foregroundColor(.orange)
                } else if let res = model.powerOptionsUpdateResult {
                    Text(L10n.format(.ocSavedToConfig, lang, URL(fileURLWithPath: res.configPath).lastPathComponent))
                        .font(.caption)
                        .foregroundColor(.green)
                }
                Spacer()
            }

            if let powerErr = model.powerOptionsUpdateError {
                Text(powerErr)
                    .font(.caption)
                    .foregroundColor(.red)
            }

            Text(L10n.text(.ocPowerFooter, lang))
                .font(.caption)
                .foregroundColor(.secondary)
        } header: {
            Text(L10n.text(.ocBootPowerFlags, lang))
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

                        if !exportStatus.isEmpty {
                            Text(exportStatus)
                                .font(.caption)
                                .foregroundColor(exportFailed ? .red : .green)
                        }

                        Spacer()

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
                            copiedBanner = L10n.format(.ocCopiedSnippet, lang, model.selectedOCMode.displayName, model.selectedInstallMode == .bootkc ? L10n.text(.commonFullSIPBootKC, lang) : L10n.text(.commonAuxKC, lang))
                        }
                        if let copiedBanner {
                            Text(copiedBanner).font(.caption).foregroundColor(.green)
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
                    .background(Color(nsColor: .textBackgroundColor))
                    .cornerRadius(6)

                    Text(L10n.text(.ocRecoveryBootArgs, lang))
                        .font(.caption).bold()
                    Text(OpenCoreValidator.emergencyKillSwitchesText())
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        .foregroundColor(.secondary)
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
                        ? L10n.format(.ocValidationMatches, lang, rep.mode.displayName, rep.installMode == .bootkc ? L10n.text(.commonFullSIPBootKC, lang) : L10n.text(.commonAuxKC, lang))
                        : L10n.format(.ocValidationIssues, lang, rep.errorCount, rep.warnCount),
                    systemImage: rep.valid ? "checkmark.seal.fill" : "xmark.octagon.fill"
                )
                .foregroundColor(rep.valid ? .green : .red)
                .bold()
                Spacer()
                Text(URL(fileURLWithPath: rep.configPath).lastPathComponent)
                    .font(.caption)
                    .foregroundColor(.secondary)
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
                .font(.caption)
            }
        }
    }

    @ViewBuilder
    private func findingRow(_ f: OpenCoreFinding) -> some View {
        HStack(alignment: .top, spacing: 6) {
            Text("[\(f.severity.rawValue)]")
                .font(.system(.caption, design: .monospaced))
                .foregroundColor(f.severity == .pass ? .green : (f.severity == .info ? .blue : (f.severity == .warn ? .orange : .red)))
            Text(f.keyPath).font(.system(.caption, design: .monospaced)).bold()
            Text(f.message).font(.caption).foregroundColor(.secondary)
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
                exportStatus = L10n.format(.ocKextExportFailed, lang, "\\(error)")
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
