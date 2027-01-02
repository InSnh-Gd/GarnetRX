// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// System check, release channel, install/upgrade, migration status, and uninstall.
struct InstallView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showUninstallConfirm = false
    @State private var showAMFIWarningConfirm = false
    @State private var showCheckDetails = false
    @State private var showActivityLog = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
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
                InstallDowngradeSectionView(model: model)
                migrationSection
                uninstallSection
                activityLogSection
            }
            .formStyle(.grouped)
            .onAppear {
                if let pf = model.preflight, pf.overallStatus != .ready {
                    showCheckDetails = true
                }
            }
            .onChange(of: model.preflight?.overallStatus) {
                if let status = model.preflight?.overallStatus, status != .ready {
                    showCheckDetails = true
                }
            }
            .sheet(isPresented: $showActivityLog) {
                activityLogSheet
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

    // MARK: - System check

    private var systemCheckSection: some View {
        Section {
            if let err = model.payloadError {
                Label(err, systemImage: "xmark.octagon.fill")
                    .foregroundStyle(.red)
            }

            if let pf = model.preflight {
                let attentionItems = pf.checks.filter { $0.level != "PASS" && $0.level != "INFO" }
                let passCount = pf.checks.filter { $0.level == "PASS" }.count

                HStack(alignment: .center, spacing: 10) {
                    Image(systemName: summaryIcon(pf.overallStatus))
                        .font(.title3)
                        .foregroundStyle(summaryColor(pf.overallStatus))
                    VStack(alignment: .leading, spacing: 2) {
                        Text(summaryTitle(pf.overallStatus))
                            .fontWeight(.semibold)
                        Text(summarySubtitle(pf, passCount: passCount))
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    if let p = model.verifiedPayload {
                        Badge(
                            text: L10n.format(.instReleaseBadge, lang, p.garnetVersion, siliconLabel(p.targetSilicon)),
                            color: .secondary
                        )
                    }
                }

                ForEach(attentionItems, id: \.name) { item in
                    preflightRow(item)
                }

                if pf.barRecommendation != .fullBar {
                    Label(L10n.text(.instRecommendedModeWarning, lang), systemImage: "exclamationmark.triangle")
                        .font(.callout)
                        .foregroundStyle(.orange)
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
                                .foregroundStyle(.secondary)
                                .textSelection(.enabled)
                        }

                        ForEach(pf.checks, id: \.name) { item in
                            preflightRow(item)
                        }

                        Divider()

                        Text(pf.barReason)
                            .foregroundStyle(.secondary)
                        Text(pf.biosReminder)
                            .foregroundStyle(.orange)
                    }
                    .font(.callout)
                    .padding(.top, 4)
                }
            } else {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.instChecking, lang))
                        .foregroundStyle(.secondary)
                }
            }

            HStack(spacing: 10) {
                StatusMessage(text: model.diagExportMessage, failed: model.diagExportFailed, inProgress: model.isExportingDiag)
                Spacer()
                Button {
                    model.exportDiagnosticsOneClick()
                } label: {
                    Label(L10n.text(.diagExportButton, lang), systemImage: "square.and.arrow.up")
                }
                .disabled(model.isExportingDiag)

                Button(L10n.text(.instRecheck, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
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
                Text(L10n.text(.instBeta, lang)).tag(ReleaseChannel.beta)
                Text(L10n.text(.instCuttingEdge, lang)).tag(ReleaseChannel.cuttingEdge)
            }
            .pickerStyle(.segmented)
            .disabled(model.isCheckingForUpdates || model.isBusy)

            if let ch = model.channelStatus {
                LabeledContent(L10n.text(.instInstalledLabel, lang)) {
                    Text(ch.installed.map { "\($0.version.canonicalString) (\(model.channelLabel($0.channel)))" } ?? L10n.text(.commonNotInstalled, lang))
                        .font(.system(.body, design: .monospaced))
                }
                LabeledContent(L10n.text(.instBundledLabel, lang)) {
                    Text(ch.bundled.map { "\($0.version.canonicalString) (\(model.channelLabel($0.channel)))" } ?? L10n.text(.commonUnavailable, lang))
                        .font(.system(.body, design: .monospaced))
                }
                if let lastVer = ch.lastKnownLatestVersion {
                    LabeledContent(L10n.text(.instLatestKnown, lang)) {
                        Text(lastVer)
                            .font(.system(.body, design: .monospaced))
                    }
                    LabeledContent(L10n.text(.instLastChecked, lang)) {
                        Text(ch.lastCheckedISO8601 ?? L10n.text(.commonSaved, lang))
                            .font(.system(.body, design: .monospaced))
                            .foregroundStyle(.secondary)
                    }
                }

                if let cfgErr = ch.configLoadError {
                    Label(cfgErr, systemImage: "exclamationmark.triangle.fill")
                        .font(.callout)
                        .foregroundStyle(.red)
                }

                if let transition = ch.bundledTransition {
                    LabeledContent(L10n.text(.instBundledTransition, lang)) {
                        Text(transitionLabel(transition.kind))
                            .foregroundStyle(
                                !transition.allowed ? Color.orange : (transition.kind == .upToDate ? Color.secondary : Color.green)
                            )
                    }
                    .help(transition.reason)
                }
            }

            HStack(spacing: 10) {
                StatusMessage(text: model.channelActionMessage, failed: model.channelActionFailed, inProgress: model.isCheckingForUpdates)
                Spacer()
                if let decision = model.channelUpdateResult?.decision,
                   !decision.allowed,
                   (decision.kind == .blockedDowngrade || decision.kind == .blockedChannelMismatch) {
                    Button {
                        model.checkForChannelUpdates(forceChannel: true)
                    } label: {
                        Label(L10n.text(.instAllowChannelDowngrade, lang), systemImage: "arrow.uturn.down")
                    }
                    .disabled(model.isCheckingForUpdates || model.isBusy)
                }
                if let releaseURL = model.channelUpdateResult?.releaseURL ?? model.channelStatus?.lastKnownReleaseURL {
                    Button {
                        model.openVerifiedReleaseURL(releaseURL)
                    } label: {
                        Label(L10n.text(.instOpenReleasePage, lang), systemImage: "safari")
                    }
                }
                Button {
                    model.checkForChannelUpdates()
                } label: {
                    Label(L10n.text(.instCheckForUpdates, lang), systemImage: "arrow.triangle.2.circlepath")
                }
                .disabled(model.isCheckingForUpdates || model.isBusy)
            }
        } header: {
            Text(L10n.text(.instChannelSection, lang))
        } footer: {
            Text(
                {
                    switch model.selectedReleaseChannel {
                    case .stable: return L10n.text(.instStableNote, lang)
                    case .beta: return L10n.text(.instBetaNote, lang)
                    case .cuttingEdge: return L10n.text(.instCuttingEdgeNote, lang)
                    }
                }()
            )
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
                    ? L10n.text(.ocBootKCModeNote, lang)
                    : L10n.text(.ocAuxModeNote, lang)
            )
            .foregroundStyle(.secondary)

            Toggle(L10n.text(.instVulkanToggle, lang), isOn: $model.installVulkanICD)
                .help(L10n.text(.instVulkanNote, lang))

            let needsNavi48Ack = model.requiresExperimentalNavi48Ack && !model.allowExperimentalNavi48
            if model.requiresExperimentalNavi48Ack {
                Toggle(L10n.text(.instNavi48Toggle, lang), isOn: $model.allowExperimentalNavi48)
            }

            let installReady = (model.preflight?.canInstall == true)

            if model.preflight?.amfiReady == false {
                GarnetCallout(kind: .warning, title: L10n.text(.instAmfiWarning, lang))
            }

            if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                let mismatchSummary = bs.mismatchedLoadedKexts.isEmpty
                    ? "Garnet.kext"
                    : bs.mismatchedLoadedKexts.joined(separator: ", ")
                GarnetCallout(
                    kind: .warning,
                    title: model.selectedInstallMode == .bootkc
                        ? L10n.format(.instInstallMismatchBootKC, lang, mismatchSummary)
                        : L10n.format(.instInstallMismatchAux, lang, mismatchSummary)
                )
            }

            if model.selectedInstallMode == .bootkc,
               let pf = model.preflight,
               (model.bootKCEFIKextsUpToDate == false
                || (pf.sip.filesystemProtectionsDisabled
                    && (model.justCompletedBootKCInstall || model.installedBundleState?.matchesCurrentPayload == true))) {
                relockFullSIPCard
            }

            if model.installActionFailed && !model.installActionMessage.isEmpty {
                GarnetCallout(
                    kind: .blocking,
                    title: L10n.text(.instInstallFailedTitle, lang),
                    message: model.installActionMessage
                ) {
                    Button(L10n.text(.instShowActivityLog, lang)) {
                        showActivityLog = true
                    }
                    .controlSize(.small)
                }
            }

            HStack(spacing: 10) {
                if !model.installActionFailed {
                    if model.installActionCancelled && !model.installActionMessage.isEmpty && !model.isInstalling {
                        Label(model.installActionMessage, systemImage: "info.circle")
                            .font(.callout)
                            .foregroundStyle(.secondary)
                    } else {
                        StatusMessage(
                            text: model.installActionMessage,
                            failed: false,
                            inProgress: model.isInstalling
                        )
                    }
                }
                Spacer()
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
            }
        } header: {
            Text(L10n.text(.instInstallUpgrade, lang))
        } footer: {
            VStack(alignment: .leading, spacing: 2) {
                Label(L10n.text(.instBeforeMacOSUpdate, lang), systemImage: "info.circle")
                    .fontWeight(.semibold)
                Text(
                    model.selectedInstallMode == .bootkc
                        ? L10n.text(.instBeforeUpdateBootKC, lang)
                        : L10n.text(.instBeforeUpdateAux, lang)
                )
            }
        }
    }

    // MARK: - Migration (lives on OpenCore & EFI; this row links there)

    private var migrationSection: some View {
        Section {
            LabeledContent(L10n.text(.migSection, lang)) {
                HStack(spacing: 8) {
                    if let st = model.bootKCMigrationStatus {
                        Badge(
                            text: BootKCMigrationSectionView.stateLabel(st.state, lang),
                            color: BootKCMigrationSectionView.stateColor(st.state)
                        )
                    }
                    Button(L10n.text(.migContinueOnOpenCore, lang)) {
                        model.selectedSection = .opencore
                    }
                    .controlSize(.small)
                }
            }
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
            .foregroundStyle(.secondary)

            Toggle(L10n.text(.instRemoveDenylist, lang), isOn: $model.removeDenylistOnUninstall)

            if uninstallBlockedByFullSIP {
                bootKCSIPMaintenanceCard
            }

            if model.uninstallActionFailed && !model.uninstallActionMessage.isEmpty {
                GarnetCallout(
                    kind: .blocking,
                    title: L10n.text(.instUninstallFailedTitle, lang),
                    message: model.uninstallActionMessage
                ) {
                    Button(L10n.text(.instShowActivityLog, lang)) {
                        showActivityLog = true
                    }
                    .controlSize(.small)
                }
            }

            HStack(spacing: 10) {
                if !model.uninstallActionFailed {
                    if model.uninstallActionCancelled && !model.uninstallActionMessage.isEmpty && !model.isUninstalling {
                        Label(model.uninstallActionMessage, systemImage: "info.circle")
                            .font(.callout)
                            .foregroundStyle(.secondary)
                    } else {
                        StatusMessage(
                            text: model.uninstallActionMessage,
                            failed: false,
                            inProgress: model.isUninstalling
                        )
                    }
                }
                Spacer()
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
            }
        } header: {
            Text(L10n.text(.instUninstallSection, lang))
        }
    }

    // MARK: - Activity log (full log in a sheet; the Diagnostics page shows it inline)

    private var lastLogLine: String {
        model.actionLog.split(separator: "\n").last.map(String.init) ?? L10n.text(.instNoActions, lang)
    }

    private var activityLogSection: some View {
        Section {
            LabeledContent(L10n.text(.instLastAction, lang)) {
                HStack(spacing: 8) {
                    if model.isBusy {
                        ProgressView().controlSize(.small)
                    }
                    Text(lastLogLine)
                        .font(.system(.callout, design: .monospaced))
                        .foregroundStyle(.secondary)
                        .lineLimit(2)
                        .truncationMode(.middle)
                        .textSelection(.enabled)
                    Button(L10n.text(.instShowActivityLog, lang)) {
                        showActivityLog = true
                    }
                    .controlSize(.small)
                }
            }
        }
    }

    private var activityLogSheet: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(L10n.text(.instActivityLog, lang))
                .font(.title3.weight(.semibold))
            ActivityLogView(log: model.actionLog, emptyText: L10n.text(.instNoActions, lang), height: 360)
            HStack {
                Button {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(model.actionLog, forType: .string)
                } label: {
                    Label(L10n.text(.instCopyLog, lang), systemImage: "doc.on.doc")
                }
                .disabled(model.actionLog.isEmpty)
                Spacer()
                Button(L10n.text(.commonDone, lang)) {
                    showActivityLog = false
                }
                .keyboardShortcut(.defaultAction)
            }
        }
        .padding(20)
        .frame(width: 640)
    }

    // MARK: - Shared cards

    private var sipSetupGuide: some View {
        GarnetCallout(
            kind: .warning,
            title: L10n.text(.instSipGuideTitle, lang),
            message: L10n.text(.instSipGuideBody, lang),
            systemImage: "lock.shield"
        ) {
            Button {
                model.selectedSection = .opencore
            } label: {
                Label(L10n.text(.ovOpenOpenCore, lang), systemImage: "checklist")
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.small)
        }
    }

    private var bootKCSIPMaintenanceCard: some View {
        VStack(alignment: .leading, spacing: 6) {
            GarnetCallout(
                kind: .warning,
                title: L10n.text(.instSipCardTitle, lang),
                message: L10n.text(.instSipCardBody, lang),
                systemImage: "lock.shield"
            ) {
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
            }
            StatusMessage(text: model.sipActionMessage, failed: model.sipActionFailed)
        }
    }

    private var relockFullSIPCard: some View {
        let efiUpToDate = (model.bootKCEFIKextsUpToDate == true)
        return VStack(alignment: .leading, spacing: 6) {
            if efiUpToDate {
                GarnetCallout(
                    kind: .success,
                    title: L10n.text(.instRelockTitle, lang),
                    message: L10n.text(.instRelockBody, lang),
                    systemImage: "checkmark.shield.fill"
                ) {
                    Button {
                        applyBootKCSipAction(unlockFs: false)
                    } label: {
                        Label(L10n.text(.instRelockButton, lang), systemImage: "lock.shield.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isMountingEFI)
                }
            } else {
                GarnetCallout(
                    kind: .warning,
                    title: L10n.text(.instNextStepEFI, lang),
                    message: model.bootKCEFIKextsUpToDate == false
                        ? L10n.text(.instNextStepEFIStale, lang)
                        : L10n.text(.instNextStepEFIMount, lang)
                ) {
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
                        Label(L10n.text(.ovOpenOpenCore, lang), systemImage: "checklist")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                }
                if let ocErr = model.ocError {
                    StatusMessage(text: ocErr, failed: true)
                }
            }
            StatusMessage(text: model.sipActionMessage, failed: model.sipActionFailed)
        }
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

    // MARK: - Rows and labels

    @ViewBuilder
    private func preflightRow(_ item: PreflightCheckItem) -> some View {
        HStack(alignment: .top, spacing: 8) {
            Image(systemName: iconName(level: item.level))
                .foregroundStyle(color(level: item.level))
                .frame(width: 16)
            VStack(alignment: .leading, spacing: 2) {
                Text(item.name)
                    .fontWeight(.medium)
                Text(item.detail)
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
            }
            Spacer()
        }
        .font(.callout)
    }

    private func transitionLabel(_ kind: ChannelTransitionKind) -> String {
        switch kind {
        case .upToDate: return L10n.text(.instTransitionUpToDate, lang)
        case .upgrade: return L10n.text(.instTransitionUpgrade, lang)
        case .channelSwitch: return L10n.text(.instTransitionChannelSwitch, lang)
        case .forcedDowngrade: return L10n.text(.instTransitionForcedDowngrade, lang)
        case .blockedDowngrade: return L10n.text(.instTransitionBlockedDowngrade, lang)
        case .blockedChannelMismatch: return L10n.text(.instTransitionBlockedChannel, lang)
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
        let modeText = pf.barRecommendation == .fullBar ? L10n.ocMode(.full, lang) : L10n.ocMode(.modeSmall, lang)
        return L10n.format(.instSummary, lang, passCount, pf.checks.count, modeText)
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

        VStack(alignment: .leading, spacing: 6) {
            GarnetCallout(
                kind: isEnabled ? .success : .warning,
                title: titleText,
                message: detailText,
                systemImage: isEnabled ? "checkmark.circle.fill" : "film.stack"
            ) {
                if !isEnabled {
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
                }
            }

            if let path = status.bundlePath, !path.hasPrefix("/Applications/") {
                Label(L10n.text(.mediaMoveApp, lang), systemImage: "folder.badge.questionmark")
                    .font(.callout)
                    .foregroundStyle(.orange)
            }

            StatusMessage(
                text: model.mediaExtensionActionMessage,
                failed: model.mediaExtensionActionFailed,
                inProgress: model.isRegisteringMediaExtension
            )
        }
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
