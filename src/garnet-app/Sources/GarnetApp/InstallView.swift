// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// System check, release channel, install/upgrade, guided migration, and uninstall.
struct InstallView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showUninstallConfirm = false
    @State private var showAMFIWarningConfirm = false
    @State private var showCheckDetails = false
    @State private var showActivityLog = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            headerBanner
                .padding(.horizontal, 20)
                .padding(.vertical, 14)
            Divider()

            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            Form {
                if let me = model.runtimeStatus?.mediaExtension,
                   me.needsUserAction || (model.showPostInstallMediaExtCard && me.embedded) {
                    Section {
                        MediaExtensionGuidanceCard(model: model, status: me)
                    } header: {
                        Text(L10n.text(.instMediaSection, lang))
                    }
                }

                systemCheckSection
                channelSection
                installSection
                BootKCMigrationSectionView(model: model)
                uninstallSection
                activityLogSection
            }
            .formStyle(.grouped)
            .onAppear {
                if let pf = model.preflight, pf.overallStatus != .ready {
                    showCheckDetails = true
                }
                if !model.actionLog.isEmpty {
                    showActivityLog = true
                }
            }
            .onChange(of: model.preflight?.overallStatus) {
                if let status = model.preflight?.overallStatus, status != .ready {
                    showCheckDetails = true
                }
            }
            .onChange(of: model.actionLog) {
                if !model.actionLog.isEmpty {
                    showActivityLog = true
                }
            }
            .confirmationDialog(
                model.selectedInstallMode == .bootkc
                    ? L10n.text(.instUninstallTitleBootKC, lang)
                    : L10n.text(.instUninstallTitleAux, lang),
                isPresented: $showUninstallConfirm,
                titleVisibility: .visible
            ) {
                Button(L10n.text(.actUninstall, lang), role: .destructive) {
                    model.runUninstall(dryRun: false)
                }
                Button(L10n.text(.commonCancel, lang), role: .cancel) {}
            } message: {
                Text(
                    model.selectedInstallMode == .bootkc
                        ? L10n.text(.instUninstallMessageBootKC, lang)
                        : L10n.text(.instUninstallMessageAux, lang)
                )
            }
            .alert(
                L10n.text(.instAmfiAlertTitle, lang),
                isPresented: $showAMFIWarningConfirm
            ) {
                Button(L10n.text(.instAmfiInstallAnyway, lang)) {
                    model.runInstall(dryRun: false)
                }
                Button(L10n.text(.commonCancel, lang), role: .cancel) {}
            } message: {
                Text(L10n.text(.instAmfiAlertBody, lang))
            }
            .alert(
                L10n.text(.instPostBootKCTitle, lang),
                isPresented: $model.showPostBootKCUpdateEFIAlert
            ) {
                if let activeURL = model.activeOpenCoreConfigURL {
                    Button(L10n.text(.instUpdateEFINow, lang)) {
                        model.configureOpenCore(at: activeURL)
                    }
                }
                Button(L10n.text(.ovOpenOpenCore, lang)) {
                    model.selectedSection = .opencore
                }
                Button(L10n.text(.instLater, lang), role: .cancel) {}
            } message: {
                Text(L10n.text(.instPostBootKCBody, lang))
            }
        }
    }

    // MARK: - Header

    private var headerBanner: some View {
        HStack {
            VStack(alignment: .leading, spacing: 4) {
                HStack(spacing: 8) {
                    Text(L10n.text(.instTitle, lang))
                        .font(.title2).bold()
                    if let p = model.verifiedPayload {
                        Text(L10n.format(.instReleaseBadge, lang, p.garnetVersion, siliconLabel(p.targetSilicon)))
                            .font(.caption)
                            .foregroundColor(.secondary)
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background(Color.secondary.opacity(0.12))
                            .cornerRadius(5)
                    }
                }
                Text(L10n.text(.instSubtitle, lang))
                    .font(.subheadline)
                    .foregroundColor(.secondary)
            }
            Spacer()
            if let pf = model.preflight {
                statusBadge(pf.overallStatus)
            }
        }
    }

    // MARK: - System check

    private var systemCheckSection: some View {
        Section {
            if let err = model.payloadError {
                Label(err, systemImage: "xmark.octagon.fill")
                    .foregroundColor(.red)
            }

            if let pf = model.preflight {
                let attentionItems = pf.checks.filter { $0.level != "PASS" && $0.level != "INFO" }
                let passCount = pf.checks.filter { $0.level == "PASS" }.count

                HStack(alignment: .center, spacing: 10) {
                    Image(systemName: summaryIcon(pf.overallStatus))
                        .font(.title3)
                        .foregroundColor(summaryColor(pf.overallStatus))
                    VStack(alignment: .leading, spacing: 2) {
                        Text(summaryTitle(pf.overallStatus))
                            .fontWeight(.semibold)
                        Text(summarySubtitle(pf, passCount: passCount))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    Spacer()
                }

                ForEach(attentionItems, id: \.name) { item in
                    preflightRow(item)
                }

                if pf.barRecommendation != .fullBar {
                    Label(
                        L10n.format(.instRecommendedModeWarning, lang, OpenCoreMode.modeSmall.displayName),
                        systemImage: "exclamationmark.triangle"
                    )
                    .font(.caption)
                    .foregroundColor(.orange)
                }

                if pf.overallStatus == .sipSetupRequired {
                    if model.selectedInstallMode == .bootkc {
                        bootKCSIPMaintenanceCard
                    } else {
                        sipSetupGuide
                    }
                }

                DisclosureGroup(L10n.text(.instCheckDetails, lang), isExpanded: $showCheckDetails) {
                    VStack(alignment: .leading, spacing: 8) {
                        if let p = model.verifiedPayload {
                            Text(L10n.format(.instComponents, lang, p.garnetVersion, p.accelVersion, p.pcibarCompatVersion, siliconLabel(p.targetSilicon), p.targetPCIIDs))
                            .font(.caption)
                            .foregroundColor(.secondary)
                        }

                        ForEach(pf.checks, id: \.name) { item in
                            preflightRow(item)
                        }

                        Divider()

                        VStack(alignment: .leading, spacing: 4) {
                            Text(L10n.format(.instRecommendedMode, lang, pf.barRecommendation == .fullBar ? OpenCoreMode.full.displayName : OpenCoreMode.modeSmall.displayName))
                            .font(.caption)
                            .fontWeight(.semibold)
                            Text(pf.barReason)
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text(pf.biosReminder)
                                .font(.caption)
                                .foregroundColor(.orange)
                        }
                    }
                    .padding(.top, 4)
                }
            } else {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.instChecking, lang))
                        .foregroundColor(.secondary)
                }
            }

            HStack(spacing: 10) {
                Button(L10n.text(.instRecheck, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)

                Button {
                    model.exportDiagnosticsOneClick()
                } label: {
                    Label(L10n.text(.diagExportSection, lang), systemImage: "square.and.arrow.up")
                }
                .disabled(model.isExportingDiag)

                if model.isExportingDiag {
                    ProgressView().controlSize(.small)
                }
                Spacer()
            }

            if !model.diagExportMessage.isEmpty {
                Text(model.diagExportMessage)
                    .font(.caption)
                    .foregroundColor(model.diagExportFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        } header: {
            Text(L10n.text(.instSystemCheck, lang))
        }
    }

    // MARK: - Release channel

    private var channelSection: some View {
        Section {
            Picker(L10n.text(.instReleaseChannel, lang), selection: Binding(
                get: { model.selectedReleaseChannel },
                set: { model.setReleaseChannel($0) }
            )) {
                Text(L10n.text(.instStable, lang)).tag(ReleaseChannel.stable)
                Text(L10n.text(.instCuttingEdge, lang)).tag(ReleaseChannel.cuttingEdge)
            }
            .pickerStyle(.segmented)
            .disabled(model.isCheckingForUpdates || model.isBusy)

            Text(
                model.selectedReleaseChannel == .stable
                    ? L10n.text(.instStableNote, lang)
                    : L10n.text(.instCuttingEdgeNote, lang)
            )
            .font(.caption)
            .foregroundColor(.secondary)

            if let ch = model.channelStatus {
                Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                    GridRow {
                        Text(L10n.text(.instInstalledLabel, lang)).bold()
                        Text(ch.installed.map { "\($0.version.canonicalString) (\(model.channelLabel($0.channel)))" } ?? L10n.text(.commonNotInstalled, lang))
                            .font(.system(.caption, design: .monospaced))
                        Text(L10n.text(.instBundledLabel, lang)).bold()
                        Text(ch.bundled.map { "\($0.version.canonicalString) (\(model.channelLabel($0.channel)))" } ?? L10n.text(.commonUnavailable, lang))
                            .font(.system(.caption, design: .monospaced))
                    }
                    if let lastVer = ch.lastKnownLatestVersion {
                        GridRow {
                            Text(L10n.text(.instLatestKnown, lang)).bold()
                            Text(lastVer)
                                .font(.system(.caption, design: .monospaced))
                            Text(L10n.text(.instLastChecked, lang)).bold()
                            Text(ch.lastCheckedISO8601 ?? L10n.text(.commonSaved, lang))
                                .font(.system(.caption, design: .monospaced))
                                .foregroundColor(.secondary)
                        }
                    }
                }
                .font(.caption)

                if let cfgErr = ch.configLoadError {
                    Label(cfgErr, systemImage: "exclamationmark.triangle.fill")
                        .font(.caption)
                        .foregroundColor(.red)
                }

                if let transition = ch.bundledTransition {
                    Text(L10n.format(.instBundledTransition, lang, transition.reason))
                        .font(.caption)
                        .foregroundColor(
                            !transition.allowed ? .orange : (transition.kind == .upToDate ? .secondary : .green)
                        )
                }
            }

            HStack(spacing: 10) {
                Button {
                    model.checkForChannelUpdates()
                } label: {
                    Label(L10n.text(.instCheckForUpdates, lang), systemImage: "arrow.triangle.2.circlepath")
                }
                .disabled(model.isCheckingForUpdates || model.isBusy)

                if let releaseURL = model.channelUpdateResult?.releaseURL ?? model.channelStatus?.lastKnownReleaseURL {
                    Button {
                        model.openVerifiedReleaseURL(releaseURL)
                    } label: {
                        Label(L10n.text(.instOpenReleasePage, lang), systemImage: "safari")
                    }
                }

                if model.isCheckingForUpdates {
                    ProgressView().controlSize(.small)
                }
                Spacer()
            }

            if !model.channelActionMessage.isEmpty {
                Text(model.channelActionMessage)
                    .font(.caption)
                    .foregroundColor(model.channelActionFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        } header: {
            Text(L10n.text(.instChannelSection, lang))
        }
    }

    // MARK: - Install

    private var installSection: some View {
        Section {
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
                    ? L10n.text(.instBootKCInstallNote, lang)
                    : L10n.text(.instAuxInstallNote, lang)
            )
            .font(.caption)
            .foregroundColor(.secondary)

            VStack(alignment: .leading, spacing: 4) {
                Label(L10n.text(.instBeforeMacOSUpdate, lang), systemImage: "exclamationmark.triangle.fill")
                    .font(.caption).bold()
                    .foregroundColor(.orange)
                Text(
                    model.selectedInstallMode == .bootkc
                        ? L10n.text(.instBeforeUpdateBootKC, lang)
                        : L10n.text(.instBeforeUpdateAux, lang)
                )
                .font(.caption)
                .foregroundColor(.secondary)
            }
            .padding(8)
            .background(Color.orange.opacity(0.1))
            .cornerRadius(6)

            VStack(alignment: .leading, spacing: 2) {
                Toggle(L10n.text(.instVulkanToggle, lang), isOn: $model.installVulkanICD)
                Text(L10n.text(.instVulkanNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            let needsNavi48Ack = model.requiresExperimentalNavi48Ack && !model.allowExperimentalNavi48
            if model.requiresExperimentalNavi48Ack {
                Toggle(L10n.text(.instNavi48Toggle, lang), isOn: $model.allowExperimentalNavi48)
            }

            let installReady = (model.preflight?.canInstall == true)

            if model.preflight?.amfiReady == false {
                Label(
                    L10n.text(.instAmfiWarning, lang),
                    systemImage: "exclamationmark.triangle.fill"
                )
                .font(.caption)
                .foregroundColor(.orange)
            }

            if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                let mismatchSummary = bs.mismatchedLoadedKexts.isEmpty
                    ? "Garnet.kext"
                    : bs.mismatchedLoadedKexts.joined(separator: ", ")
                Label(
                    model.selectedInstallMode == .bootkc
                        ? L10n.format(.instInstallMismatchBootKC, lang, mismatchSummary)
                        : L10n.format(.instInstallMismatchAux, lang, mismatchSummary),
                    systemImage: "exclamationmark.triangle.fill"
                )
                .font(.caption)
                .foregroundColor(.orange)
            }

            if model.selectedInstallMode == .bootkc,
               let pf = model.preflight,
               (model.bootKCEFIKextsUpToDate == false
                || (pf.sip.filesystemProtectionsDisabled
                    && (model.justCompletedBootKCInstall || model.installedBundleState?.matchesCurrentPayload == true))) {
                relockFullSIPCard
            }

            HStack(spacing: 12) {
                Button {
                    model.runInstall(dryRun: true)
                } label: {
                    Label(L10n.text(.instPreviewChanges, lang), systemImage: "doc.text.magnifyingglass")
                }
                .disabled(model.isBusy || !installReady || needsNavi48Ack)

                Button {
                    if model.preflight?.amfiReady == false {
                        showAMFIWarningConfirm = true
                    } else {
                        model.runInstall(dryRun: false)
                    }
                } label: {
                    Label(L10n.text(.instInstallOrUpgrade, lang), systemImage: "square.and.arrow.down")
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isBusy || !installReady || needsNavi48Ack)

                Spacer()
            }
        } header: {
            Text(L10n.text(.instInstallUpgrade, lang))
        }
    }

    // MARK: - Uninstall

    private var uninstallSection: some View {
        Section {
            let uninstallBlockedByFullSIP = (model.preflight?.sip.filesystemProtectionsDisabled == false)
                && (model.installedBundleState?.anyProtectedBundlePresent == true)

            Text(
                model.selectedInstallMode == .bootkc
                    ? L10n.text(.instUninstallNoteBootKC, lang)
                    : L10n.text(.instUninstallNoteAux, lang)
            )
            .font(.caption)
            .foregroundColor(.secondary)

            Toggle(L10n.text(.instRemoveDenylist, lang), isOn: $model.removeDenylistOnUninstall)

            if uninstallBlockedByFullSIP {
                bootKCSIPMaintenanceCard
            }

            HStack(spacing: 12) {
                Button(L10n.text(.instPreviewUninstall, lang)) {
                    model.runUninstall(dryRun: true)
                }
                .disabled(model.isBusy)

                Button(role: .destructive) {
                    showUninstallConfirm = true
                } label: {
                    Label(L10n.text(.instUninstallAction, lang), systemImage: "trash")
                }
                .disabled(model.isBusy || uninstallBlockedByFullSIP)

                Spacer()
            }
        } header: {
            Text(L10n.text(.instUninstallSection, lang))
        }
    }

    private var activityLogSection: some View {
        Section {
            DisclosureGroup(L10n.text(.instActivityLog, lang), isExpanded: $showActivityLog) {
                ScrollView {
                    Text(model.actionLog.isEmpty ? L10n.text(.instNoActions, lang) : model.actionLog)
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
                .frame(height: 150)
                .padding(.top, 4)
            }
        }
    }

    // MARK: - Shared cards

    private var sipSetupGuide: some View {
        VStack(alignment: .leading, spacing: 6) {
            Label(L10n.text(.instSipGuideTitle, lang), systemImage: "lock.shield")
                .fontWeight(.semibold)
                .foregroundColor(.orange)
            Text(L10n.text(.instSipGuideBody, lang))
                .font(.caption)
            HStack(spacing: 8) {
                Button {
                    model.selectedSection = .opencore
                } label: {
                    Label(L10n.text(.instOpenOpenCorePage, lang), systemImage: "checklist")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                Spacer()
            }
        }
        .padding(8)
        .background(Color.orange.opacity(0.1))
        .cornerRadius(6)
    }

    private var bootKCSIPMaintenanceCard: some View {
        VStack(alignment: .leading, spacing: 6) {
            Label(L10n.text(.instSipCardTitle, lang), systemImage: "lock.shield")
                .fontWeight(.semibold)
                .foregroundColor(.orange)
            Text(L10n.text(.instSipCardBody, lang))
                .font(.caption)
            HStack(spacing: 8) {
                if model.activeOpenCoreConfigURL == nil,
                   let part = model.selectedEFIPartition,
                   !part.isMounted {
                    Button {
                        model.mountSelectedEFI()
                    } label: {
                        Label(L10n.text(.ocMountEFI, lang), systemImage: "externaldrive.badge.plus")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isMountingEFI)
                }
                Button {
                    applyBootKCSipAction(unlockFs: true)
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil
                            ? L10n.text(.instUnlockFilesystem, lang)
                            : L10n.text(.instUnlockFilesystemPick, lang),
                        systemImage: "lock.open.fill"
                    )
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                .disabled(model.isBusy || model.isMountingEFI)
                Spacer()
            }
            if !model.sipActionMessage.isEmpty {
                Text(model.sipActionMessage)
                    .font(.caption)
                    .foregroundColor(model.sipActionFailed ? .red : .green)
            }
        }
        .padding(8)
        .background(Color.orange.opacity(0.1))
        .cornerRadius(6)
    }

    private var relockFullSIPCard: some View {
        let efiUpToDate = (model.bootKCEFIKextsUpToDate == true)
        return VStack(alignment: .leading, spacing: 6) {
            if efiUpToDate {
                Label(L10n.text(.instRelockTitle, lang), systemImage: "checkmark.shield.fill")
                    .fontWeight(.semibold)
                    .foregroundColor(.green)
                Text(L10n.text(.instRelockBody, lang))
                    .font(.caption)
                HStack(spacing: 8) {
                    Button {
                        applyBootKCSipAction(unlockFs: false)
                    } label: {
                        Label(L10n.text(.instRelockButton, lang), systemImage: "lock.shield.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isMountingEFI)
                    Spacer()
                }
            } else {
                Label(L10n.text(.instNextStepEFI, lang), systemImage: "exclamationmark.triangle.fill")
                    .fontWeight(.semibold)
                    .foregroundColor(.orange)
                Text(
                    model.bootKCEFIKextsUpToDate == false
                        ? L10n.text(.instNextStepEFIStale, lang)
                        : L10n.text(.instNextStepEFIMount, lang)
                )
                .font(.caption)
                HStack(spacing: 8) {
                    if let activeURL = model.activeOpenCoreConfigURL {
                        Button {
                            model.configureOpenCore(at: activeURL)
                        } label: {
                            Label(L10n.text(.instUpdateEFINow, lang), systemImage: "slider.horizontal.3")
                        }
                        .buttonStyle(.borderedProminent)
                        .controlSize(.small)
                        .disabled(model.isBusy || model.isMountingEFI)
                    } else if let part = model.selectedEFIPartition,
                              !part.isMounted {
                        Button {
                            model.mountSelectedEFI()
                        } label: {
                            Label(L10n.text(.ocMountEFI, lang), systemImage: "externaldrive.badge.plus")
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || model.isMountingEFI)
                    }
                    Button {
                        model.selectedSection = .opencore
                    } label: {
                        Label(L10n.text(.instOpenOpenCorePage, lang), systemImage: "checklist")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                    Spacer()
                }
                if let ocErr = model.ocError {
                    Text(ocErr)
                        .font(.caption)
                        .foregroundColor(.red)
                }
            }
            if !model.sipActionMessage.isEmpty {
                Text(model.sipActionMessage)
                    .font(.caption)
                    .foregroundColor(model.sipActionFailed ? .red : .green)
            }
        }
        .padding(8)
        .background((efiUpToDate ? Color.green : Color.orange).opacity(0.1))
        .cornerRadius(6)
    }

    private func applyBootKCSipAction(unlockFs: Bool) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.setOpenCoreBootKCSipFsMode(unlockFs: unlockFs, at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = unlockFs ? L10n.text(.ocPromptUnlockProtection, lang) : L10n.text(.ocPromptRelockSip, lang)
            panel.message = L10n.text(.commonSelectEFIPrompt, lang)
            if panel.runModal() == .OK, let u = panel.url {
                model.setOpenCoreBootKCSipFsMode(unlockFs: unlockFs, at: u)
            }
        }
    }

    // MARK: - Rows and badges

    @ViewBuilder
    private func preflightRow(_ item: PreflightCheckItem) -> some View {
        HStack(alignment: .top, spacing: 8) {
            Image(systemName: iconName(level: item.level))
                .foregroundColor(color(level: item.level))
                .frame(width: 16)
            VStack(alignment: .leading, spacing: 2) {
                Text(item.name)
                    .font(.caption)
                    .fontWeight(.medium)
                Text(item.detail)
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
            Spacer()
        }
    }

    private func siliconLabel(_ raw: String) -> String {
        ["navi48": "Navi 48", "navi44": "Navi 44", "rdna4": "RDNA 4"][raw] ?? raw
    }

    private func summaryIcon(_ s: PreflightStatus) -> String {
        switch s {
        case .ready: return "checkmark.circle.fill"
        case .sipSetupRequired: return "lock.shield.fill"
        case .blocked: return "xmark.octagon.fill"
        }
    }

    private func summaryColor(_ s: PreflightStatus) -> Color {
        switch s {
        case .ready: return .green
        case .sipSetupRequired: return .orange
        case .blocked: return .red
        }
    }

    private func summaryTitle(_ s: PreflightStatus) -> String {
        switch s {
        case .ready: return L10n.text(.instReadyToInstall, lang)
        case .sipSetupRequired: return L10n.text(.instSipNeeded, lang)
        case .blocked: return L10n.text(.instRequirementsNotMet, lang)
        }
    }

    private func summarySubtitle(_ pf: PreflightReport, passCount: Int) -> String {
        let modeText = pf.barRecommendation == .fullBar ? OpenCoreMode.full.displayName : OpenCoreMode.modeSmall.displayName
        return L10n.format(.instSummary, lang, passCount, pf.checks.count, modeText)
    }

    private func statusBadge(_ s: PreflightStatus) -> some View {
        let (label, col): (String, Color) = {
            switch s {
            case .ready: return (L10n.text(.instStatusReady, lang), .green)
            case .sipSetupRequired: return (L10n.text(.instStatusSipSetup, lang), .orange)
            case .blocked: return (L10n.text(.instStatusBlocked, lang), .red)
            }
        }()
        return Text(label)
            .font(.caption).bold()
            .padding(.horizontal, 10)
            .padding(.vertical, 5)
            .background(col.opacity(0.18))
            .foregroundColor(col)
            .cornerRadius(6)
    }

    private func iconName(level: String) -> String {
        switch level {
        case "PASS": return "checkmark.circle.fill"
        case "INFO": return "info.circle.fill"
        case "WARN": return "exclamationmark.triangle.fill"
        default: return "xmark.octagon.fill"
        }
    }

    private func color(level: String) -> Color {
        switch level {
        case "PASS": return .green
        case "INFO": return .blue
        case "WARN": return .orange
        default: return .red
        }
    }
}

struct MediaExtensionGuidanceCard: View {
    @ObservedObject var model: GarnetAppModel
    let status: MediaExtensionStatus

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        let isEnabled = status.enabled
        let accent: Color = isEnabled ? .green : .orange

        VStack(alignment: .leading, spacing: 6) {
            Label(titleText, systemImage: isEnabled ? "checkmark.circle.fill" : "film.stack")
                .font(.caption).bold()
                .foregroundColor(accent)

            Text(detailText)
                .font(.caption)
                .foregroundColor(.secondary)

            if let path = status.bundlePath, !path.hasPrefix("/Applications/") {
                Text(L10n.text(.mediaMoveApp, lang))
                    .font(.caption)
                    .foregroundColor(.orange)
            }

            if !isEnabled {
                HStack(spacing: 10) {
                    Button {
                        model.openMediaExtensionSettings()
                    } label: {
                        Label(L10n.text(.mediaOpenSettings, lang), systemImage: "gearshape")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)

                    Button {
                        model.registerMediaExtension()
                    } label: {
                        Label(L10n.text(.mediaRegister, lang), systemImage: "arrow.triangle.2.circlepath")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isRegisteringMediaExtension)

                    Button(L10n.text(.commonRefresh, lang)) {
                        model.refreshAll()
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isRegisteringMediaExtension)

                    if model.isRegisteringMediaExtension {
                        ProgressView()
                            .controlSize(.small)
                    }
                }
            }

            if !model.mediaExtensionActionMessage.isEmpty {
                Text(model.mediaExtensionActionMessage)
                    .font(.caption)
                    .foregroundColor(model.mediaExtensionActionFailed ? .orange : .green)
            }
        }
        .padding(8)
        .background(accent.opacity(0.1))
        .cornerRadius(6)
    }

    private var titleText: String {
        switch status.state {
        case .enabled: return L10n.text(.mediaTitleEnabled, lang)
        case .disabled: return L10n.text(.mediaTitleDisabled, lang)
        case .registeredNotEnabled: return L10n.text(.mediaTitleApprove, lang)
        case .embeddedNotRegistered: return L10n.text(.mediaTitleRegister, lang)
        case .notEmbedded: return L10n.text(.mediaTitleNotIncluded, lang)
        }
    }

    private var detailText: String {
        switch status.state {
        case .enabled: return L10n.text(.mediaBodyEnabled, lang)
        case .disabled, .registeredNotEnabled: return L10n.text(.mediaBodyApprove, lang)
        case .embeddedNotRegistered: return L10n.text(.mediaBodyRegister, lang)
        case .notEmbedded: return L10n.text(.mediaBodyNotIncluded, lang)
        }
    }
}
