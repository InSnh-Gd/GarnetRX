// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Three reboot-verified steps from legacy AuxKC to Full SIP (BootKC).
struct BootKCMigrationSectionView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showResetConfirm: Bool = false
    @State private var showRollbackDetails: Bool = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        Section {
            if let st = model.bootKCMigrationStatus {
                statusHeader(st)

                if let err = st.stateLoadError {
                    Label(L10n.format(.migStateFileError, lang, err), systemImage: "xmark.octagon.fill")
                        .font(.callout)
                        .foregroundStyle(.red)
                }

                if let d24Warn = st.darwin24Warning {
                    GarnetCallout(kind: .warning, title: L10n.text(.migDarwinNotice, lang), message: d24Warn)
                }

                LabeledContent(L10n.text(.migNextAction, lang)) {
                    Text(st.nextActionSummary)
                        .foregroundStyle(nextActionColor(st.nextAction))
                        .multilineTextAlignment(.trailing)
                }
                LabeledContent(L10n.text(.migLiveSIP, lang)) {
                    Text(sipSummary(st))
                        .font(.system(.body, design: .monospaced))
                }

                stepRows(st)

                DisclosureGroup(L10n.text(.migRollbackDetails, lang), isExpanded: $showRollbackDetails) {
                    LabeledContent(L10n.text(.migBootKCLateBind, lang)) {
                        Text(st.liveVerification.bootKCLateBindStatus)
                            .font(.system(.callout, design: .monospaced))
                            .foregroundStyle(st.liveVerification.isBootKCArmed ? Color.green : Color.secondary)
                    }
                    .help(L10n.text(.migBootKCLateBindHelp, lang))
                    LabeledContent(L10n.text(.migAccel, lang)) {
                        Text(st.liveVerification.accelVerdict)
                            .font(.system(.callout, design: .monospaced))
                            .foregroundStyle(st.liveVerification.isAccelArmed ? Color.green : Color.secondary)
                    }
                    LabeledContent(L10n.text(.migTier, lang)) {
                        Text(st.liveVerification.garnetTier)
                            .font(.system(.callout, design: .monospaced))
                            .foregroundStyle(st.liveVerification.isTierFull ? Color.green : Color.secondary)
                    }
                    LabeledContent(L10n.text(.migLegacyAuxKC, lang)) {
                        Text(
                            st.liveVerification.legacyAuxKCPresent
                                ? (st.legacyAuxKCPathsPresent.count == 1
                                    ? L10n.text(.migPresentPathsOne, lang)
                                    : L10n.format(.migPresentPathsMany, lang, st.legacyAuxKCPathsPresent.count))
                                : L10n.text(.migClean, lang)
                        )
                        .foregroundStyle(st.liveVerification.legacyAuxKCPresent ? Color.orange : Color.green)
                    }
                    LabeledContent(L10n.text(.migESPRecovery, lang)) {
                        Text(espRecoveryLabel(st.espRecovery))
                            .foregroundStyle(espRecoveryColor(st.espRecovery))
                    }
                    VStack(alignment: .leading, spacing: 4) {
                        Text(st.rollbackGuidance)
                        Text(L10n.format(.migStateFile, lang, st.stateFilePath))
                            .font(.system(.callout, design: .monospaced))
                        Text(L10n.format(.migTargetConfig, lang, st.configPath ?? L10n.text(.migTargetNotMounted, lang)))
                            .font(.system(.callout, design: .monospaced))
                    }
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
                    .padding(.top, 4)
                }

                if st.state != .notStarted {
                    HStack {
                        Spacer()
                        Button(L10n.text(.migReset, lang), role: .destructive) {
                            showResetConfirm = true
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy)
                    }
                }
            } else {
                HStack(spacing: 8) {
                    Text(L10n.text(.migUnavailable, lang))
                        .foregroundStyle(.secondary)
                    Spacer()
                    Button(L10n.text(.commonRefresh, lang)) {
                        model.refreshBootKCMigrationStatus()
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                }
            }

            StatusMessage(
                text: model.bootKCMigrationMessage,
                failed: model.bootKCMigrationFailed,
                inProgress: model.isBusy && !model.bootKCMigrationFailed
            )
        } header: {
            Text(L10n.text(.migSection, lang))
        } footer: {
            Text(L10n.text(.migIntro, lang))
        }
        .confirmationDialog(
            L10n.text(.migResetTitle, lang),
            isPresented: $showResetConfirm,
            titleVisibility: .visible
        ) {
            Button(L10n.text(.migResetConfirm, lang), role: .destructive) {
                model.resetBootKCMigrationState()
            }
            Button(L10n.text(.commonCancel, lang), role: .cancel) {}
        } message: {
            Text(L10n.text(.migResetMessage, lang))
        }
    }

    // MARK: - Sub-views

    private func statusHeader(_ st: BootKCMigrationHostStatus) -> some View {
        HStack(spacing: 8) {
            Badge(text: Self.stateLabel(st.state, lang), color: Self.stateColor(st.state))

            Text(st.macOSLabel ?? "Darwin \(st.darwinRelease)")
                .foregroundStyle(.secondary)

            Spacer()

            Button {
                model.refreshBootKCMigrationStatus()
            } label: {
                Label(L10n.text(.commonRefresh, lang), systemImage: "arrow.clockwise")
            }
            .controlSize(.small)
            .disabled(model.isBusy)
        }
    }

    private enum StepProgress {
        case done, current, upcoming
    }

    private func stepProgress(_ step: Int, _ state: BootKCMigrationStepState) -> StepProgress {
        let completedSteps: Int
        switch state {
        case .notStarted: completedSteps = 0
        case .bootKCStagedPendingReboot: completedSteps = 1
        case .legacyPurgedPendingReboot: completedSteps = 2
        case .completed: completedSteps = 3
        }
        if step <= completedSteps { return .done }
        return step == completedSteps + 1 ? .current : .upcoming
    }

    private func stepRows(_ st: BootKCMigrationHostStatus) -> some View {
        let canPreviewStage = (st.state == .notStarted) && (model.payloadURL != nil)
        let canPreviewPurge = (st.state == .bootKCStagedPendingReboot)
        let canExecutePurge = canPreviewPurge
            && st.liveVerification.isBootKCArmed
            && st.liveVerification.isAccelArmed
            && st.fsProtectionsDisabled
        let canPreviewTighten = (st.state == .legacyPurgedPendingReboot)
        let canExecuteTighten = canPreviewTighten
            && st.liveVerification.isBootKCArmed
            && st.liveVerification.isAccelArmed
            && st.liveVerification.isTierFull
            && !st.liveVerification.legacyAuxKCPresent

        return VStack(alignment: .leading, spacing: 8) {
            stepRow(
                title: L10n.text(.migStepOneTitle, lang),
                progress: stepProgress(1, st.state),
                isNext: st.nextAction == .stageBootKC,
                previewEnabled: canPreviewStage,
                runEnabled: canPreviewStage,
                runTitle: L10n.text(.migRunStepOne, lang),
                onPreview: {
                    pickConfigOrUseActive(prompt: L10n.text(.migPromptPreviewStepOne, lang)) { url in
                        model.runBootKCMigrationStage(configURL: url, dryRun: true)
                    }
                },
                onRun: {
                    pickConfigOrUseActive(prompt: L10n.text(.migPromptStage, lang)) { url in
                        model.runBootKCMigrationStage(configURL: url, dryRun: false)
                    }
                }
            )

            stepRow(
                title: L10n.text(.migStepTwoTitle, lang),
                progress: stepProgress(2, st.state),
                isNext: st.nextAction == .verifyAndPurgeLegacy,
                previewEnabled: canPreviewPurge,
                runEnabled: canExecutePurge,
                runTitle: L10n.text(.migRunStepTwo, lang),
                onPreview: { model.runBootKCMigrationPurgeLegacy(dryRun: true) },
                onRun: { model.runBootKCMigrationPurgeLegacy(dryRun: false) }
            )

            stepRow(
                title: L10n.text(.migStepThreeTitle, lang),
                progress: stepProgress(3, st.state),
                isNext: st.nextAction == .tightenFullSIP,
                previewEnabled: canPreviewTighten,
                runEnabled: canExecuteTighten,
                runTitle: L10n.text(.migRunStepThree, lang),
                onPreview: {
                    pickConfigOrUseActive(prompt: L10n.text(.migPromptPreviewStepThree, lang)) { url in
                        model.runBootKCMigrationTightenSip(configURL: url, dryRun: true)
                    }
                },
                onRun: {
                    pickConfigOrUseActive(prompt: L10n.text(.migPromptTighten, lang)) { url in
                        model.runBootKCMigrationTightenSip(configURL: url, dryRun: false)
                    }
                }
            )
        }
        .padding(.vertical, 2)
    }

    private func stepRow(
        title: String,
        progress: StepProgress,
        isNext: Bool,
        previewEnabled: Bool,
        runEnabled: Bool,
        runTitle: String,
        onPreview: @escaping () -> Void,
        onRun: @escaping () -> Void
    ) -> some View {
        HStack(spacing: 8) {
            Image(systemName: progressSymbol(progress))
                .foregroundStyle(progressColor(progress))
                .frame(width: 16)
            Text(title)
                .fontWeight(progress == .current ? .semibold : .regular)
                .foregroundStyle(progress == .upcoming ? Color.secondary : Color.primary)
            Spacer()
            Button(L10n.text(.migPreview, lang), action: onPreview)
                .controlSize(.small)
                .disabled(model.isBusy || !previewEnabled)

            let runButton = Button(runTitle, action: onRun)
                .controlSize(.small)
                .disabled(model.isBusy || !runEnabled)
            if isNext {
                runButton.buttonStyle(.borderedProminent)
            } else {
                runButton
            }
        }
    }

    private func progressSymbol(_ progress: StepProgress) -> String {
        switch progress {
        case .done: return "checkmark.circle.fill"
        case .current: return "circle.inset.filled"
        case .upcoming: return "circle"
        }
    }

    private func progressColor(_ progress: StepProgress) -> Color {
        switch progress {
        case .done: return .green
        case .current: return .accentColor
        case .upcoming: return .secondary
        }
    }

    private func pickConfigOrUseActive(prompt: String, action: @escaping (URL) -> Void) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            action(active)
            return
        }
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = prompt
        panel.message = L10n.text(.commonSelectEFIPrompt, lang)
        if panel.runModal() == .OK, let url = panel.url {
            action(url)
        }
    }

    // MARK: - Labels (shared with the Install page status row)

    static func stateLabel(_ state: BootKCMigrationStepState, _ lang: ResolvedAppLanguage) -> String {
        switch state {
        case .notStarted: return L10n.text(.migStateNotStarted, lang)
        case .bootKCStagedPendingReboot: return L10n.text(.migStateStaged, lang)
        case .legacyPurgedPendingReboot: return L10n.text(.migStatePurged, lang)
        case .completed: return L10n.text(.migStateCompleted, lang)
        }
    }

    static func stateColor(_ state: BootKCMigrationStepState) -> Color {
        switch state {
        case .notStarted: return .secondary
        case .bootKCStagedPendingReboot: return .orange
        case .legacyPurgedPendingReboot: return .blue
        case .completed: return .green
        }
    }

    private func nextActionColor(_ action: BootKCMigrationAction) -> Color {
        switch action {
        case .completed: return .green
        case .blocked: return .orange
        case .stageBootKC, .verifyAndPurgeLegacy, .tightenFullSIP: return .primary
        }
    }

    private func sipSummary(_ st: BootKCMigrationHostStatus) -> String {
        let hex = st.currentCSRHex ?? L10n.text(.commonUnknown, lang)
        return st.fsProtectionsDisabled
            ? L10n.format(.migFsUnlocked, lang, hex)
            : L10n.format(.migFsLocked, lang, hex)
    }

    private func espRecoveryLabel(_ rec: BootKCESPRecoveryState?) -> String {
        guard let rec else { return L10n.text(.migESPMountToInspect, lang) }
        if rec.recoverEFIPresent && rec.dualSlotRollbackBackupPresent {
            return L10n.text(.migESPReady, lang)
        }
        if rec.recoverEFIPresent {
            return L10n.text(.migESPPresent, lang)
        }
        return L10n.text(.migESPPreparedOnStepOne, lang)
    }

    private func espRecoveryColor(_ rec: BootKCESPRecoveryState?) -> Color {
        guard let rec else { return .secondary }
        return (rec.recoverEFIPresent && rec.dualSlotRollbackBackupPresent) ? .green : .secondary
    }
}
