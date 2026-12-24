// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Three reboot-verified steps from legacy AuxKC to Full SIP Pure BootKC.
struct BootKCMigrationSectionView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showResetConfirm: Bool = false
    @State private var showRollbackDetails: Bool = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        Section {
            Text(L10n.text(.migIntro, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            if let st = model.bootKCMigrationStatus {
                statusHeader(st)

                if let err = st.stateLoadError {
                    Label(L10n.format(.migStateFileError, lang, err), systemImage: "xmark.octagon.fill")
                        .font(.caption)
                        .foregroundColor(.red)
                }

                if let d24Warn = st.darwin24Warning {
                    VStack(alignment: .leading, spacing: 4) {
                        Label(L10n.text(.migDarwinNotice, lang), systemImage: "exclamationmark.triangle.fill")
                            .font(.caption).bold()
                            .foregroundColor(.orange)
                        Text(d24Warn)
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    .padding(8)
                    .background(Color.orange.opacity(0.10))
                    .cornerRadius(6)
                }

                liveStateGrid(st)
                stepRows(st)

                if st.state != .notStarted {
                    HStack {
                        Button(L10n.text(.migReset, lang), role: .destructive) {
                            showResetConfirm = true
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy)
                        Spacer()
                    }
                }

                DisclosureGroup(L10n.text(.migRollbackDetails, lang), isExpanded: $showRollbackDetails) {
                    VStack(alignment: .leading, spacing: 4) {
                        Text(st.rollbackGuidance)
                        Text(L10n.format(.migStateFile, lang, st.stateFilePath))
                            .font(.system(.caption, design: .monospaced))
                        Text(L10n.format(.migTargetConfig, lang, st.configPath ?? L10n.text(.migTargetNotMounted, lang)))
                            .font(.system(.caption, design: .monospaced))
                    }
                    .font(.caption)
                    .foregroundColor(.secondary)
                    .textSelection(.enabled)
                    .padding(.top, 4)
                }
                .font(.caption)
            } else {
                HStack(spacing: 8) {
                    Text(L10n.text(.migUnavailable, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Button(L10n.text(.commonRefresh, lang)) {
                        model.refreshBootKCMigrationStatus()
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                    Spacer()
                }
            }

            if !model.bootKCMigrationMessage.isEmpty {
                Text(model.bootKCMigrationMessage)
                    .font(.caption)
                    .foregroundColor(model.bootKCMigrationFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        } header: {
            Text(L10n.text(.migSection, lang))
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
            Badge(text: migrationStateLabel(st.state), color: migrationStateColor(st.state))

            Text(st.macOSLabel ?? "Darwin \(st.darwinRelease)")
                .font(.caption)
                .foregroundColor(.secondary)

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

    private func liveStateGrid(_ st: BootKCMigrationHostStatus) -> some View {
        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
            GridRow {
                Text(L10n.text(.migNextAction, lang)).bold()
                Text(st.nextActionSummary)
                    .foregroundColor(nextActionColor(st.nextAction))
                    .gridCellColumns(3)
            }
            GridRow {
                Text(L10n.text(.migBootKCLateBind, lang)).bold()
                Text(st.liveVerification.bootKCLateBindStatus)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(st.liveVerification.isBootKCArmed ? .green : .secondary)
                Text(L10n.text(.migAccel, lang)).bold()
                Text(st.liveVerification.accelVerdict)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(st.liveVerification.isAccelArmed ? .green : .secondary)
            }
            GridRow {
                Text(L10n.text(.migTier, lang)).bold()
                Text(st.liveVerification.garnetTier)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(st.liveVerification.isTierFull ? .green : .secondary)
                Text(L10n.text(.migLegacyAuxKC, lang)).bold()
                Text(
                    st.liveVerification.legacyAuxKCPresent
                        ? (st.legacyAuxKCPathsPresent.count == 1
                            ? L10n.text(.migPresentPathsOne, lang)
                            : L10n.format(.migPresentPathsMany, lang, st.legacyAuxKCPathsPresent.count))
                        : L10n.text(.migClean, lang)
                )
                .foregroundColor(st.liveVerification.legacyAuxKCPresent ? .orange : .green)
            }
            GridRow {
                Text(L10n.text(.migLiveSIP, lang)).bold()
                Text(sipSummary(st))
                    .font(.system(.caption, design: .monospaced))
                Text(L10n.text(.migESPRecovery, lang)).bold()
                Text(espRecoveryLabel(st.espRecovery))
                    .foregroundColor(espRecoveryColor(st.espRecovery))
            }
        }
        .font(.caption)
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
                isNext: st.nextAction == .verifyAndPurgeLegacy,
                previewEnabled: canPreviewPurge,
                runEnabled: canExecutePurge,
                runTitle: L10n.text(.migRunStepTwo, lang),
                onPreview: { model.runBootKCMigrationPurgeLegacy(dryRun: true) },
                onRun: { model.runBootKCMigrationPurgeLegacy(dryRun: false) }
            )

            stepRow(
                title: L10n.text(.migStepThreeTitle, lang),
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
        .padding(.top, 2)
    }

    private func stepRow(
        title: String,
        isNext: Bool,
        previewEnabled: Bool,
        runEnabled: Bool,
        runTitle: String,
        onPreview: @escaping () -> Void,
        onRun: @escaping () -> Void
    ) -> some View {
        HStack(spacing: 8) {
            Text(title)
                .font(.caption).bold()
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

    // MARK: - Labels

    private func migrationStateLabel(_ state: BootKCMigrationStepState) -> String {
        switch state {
        case .notStarted: return L10n.text(.migStateNotStarted, lang)
        case .bootKCStagedPendingReboot: return L10n.text(.migStateStaged, lang)
        case .legacyPurgedPendingReboot: return L10n.text(.migStatePurged, lang)
        case .completed: return L10n.text(.migStateCompleted, lang)
        }
    }

    private func migrationStateColor(_ state: BootKCMigrationStepState) -> Color {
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
