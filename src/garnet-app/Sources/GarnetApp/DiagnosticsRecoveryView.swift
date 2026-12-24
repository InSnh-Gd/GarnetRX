// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Boot watchdog state, AuxKC recovery, diagnostics export, and the shared activity log.
struct DiagnosticsRecoveryView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showActivityLog = false
    @State private var showAuxKCRecovery = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            Form {
                watchdogSection
                exportSection
                auxKCSection
                activityLogSection
            }
            .formStyle(.grouped)
            .onAppear {
                if !model.actionLog.isEmpty {
                    showActivityLog = true
                }
                if model.selectedInstallMode == .auxkc {
                    showAuxKCRecovery = true
                }
            }
            .onChange(of: model.actionLog) {
                if !model.actionLog.isEmpty {
                    showActivityLog = true
                }
            }
        }
    }

    // MARK: - Watchdog

    /// The reset button is the primary action only when the watchdog has something to clear.
    private var watchdogNeedsReset: Bool {
        guard let st = model.runtimeStatus else { return false }
        return st.bootWatchdog.state == .parked || st.bootWatchdog.failCount > 0
    }

    private var watchdogSection: some View {
        Section {
            if let st = model.runtimeStatus {
                LabeledContent(L10n.text(.diagWatchdogState, lang)) {
                    Text(watchdogLabel(st.bootWatchdog.state))
                        .foregroundStyle(watchdogColor(st.bootWatchdog.state))
                }
                LabeledContent(L10n.text(.diagWatchdogFailCount, lang)) {
                    Text("\(st.bootWatchdog.failCount)")
                }
            }

            HStack(spacing: 10) {
                if model.isBusy {
                    ProgressView().controlSize(.small)
                }
                Spacer()
                if watchdogNeedsReset {
                    resetWatchdogButton
                        .buttonStyle(.borderedProminent)
                } else {
                    resetWatchdogButton
                }
            }
        } header: {
            Text(L10n.text(.diagWatchdogSection, lang))
        } footer: {
            Text(L10n.text(.diagResetWatchdogNote, lang))
        }
    }

    private var resetWatchdogButton: some View {
        Button {
            model.resetBootWatchdog()
        } label: {
            Label(L10n.text(.diagResetWatchdog, lang), systemImage: "arrow.clockwise.circle.fill")
        }
        .disabled(model.isBusy)
    }

    private func watchdogLabel(_ state: BootWatchdogState) -> String {
        switch state {
        case .healthy: return L10n.text(.diagWatchdogHealthy, lang)
        case .armed: return L10n.text(.diagWatchdogArmed, lang)
        case .parked: return L10n.text(.diagWatchdogParked, lang)
        case .bypassed: return L10n.text(.diagWatchdogBypassed, lang)
        case .unavailable: return L10n.text(.commonUnavailable, lang)
        }
    }

    private func watchdogColor(_ state: BootWatchdogState) -> Color {
        switch state {
        case .healthy: return .green
        case .armed: return .secondary
        case .parked: return .orange
        case .bypassed, .unavailable: return .secondary
        }
    }

    // MARK: - AuxKC

    private var auxKCSection: some View {
        Section {
            DisclosureGroup(L10n.text(.diagAuxKCSection, lang), isExpanded: $showAuxKCRecovery) {
                Text(L10n.text(.diagAuxKCNote, lang))
                    .foregroundStyle(.secondary)

                HStack(spacing: 10) {
                    if model.isBusy {
                        ProgressView().controlSize(.small)
                    }
                    Spacer()
                    Button {
                        model.runRebuildAux(dryRun: true)
                    } label: {
                        Label(L10n.text(.diagCheckLayout, lang), systemImage: "checkmark.shield")
                    }
                    .disabled(model.isBusy)

                    Button {
                        model.runRebuildAux(dryRun: false)
                    } label: {
                        Label(L10n.text(.diagRebuildAux, lang), systemImage: "arrow.triangle.2.circlepath")
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy)
                }
            }
        }
    }

    // MARK: - Export

    private var exportSection: some View {
        Section {
            HStack(spacing: 10) {
                StatusMessage(text: model.diagExportMessage, failed: model.diagExportFailed, inProgress: model.isExportingDiag)
                Spacer()
                if let exportedURL = model.lastExportedDiagURL {
                    Button(L10n.text(.commonRevealInFinder, lang)) {
                        NSWorkspace.shared.activateFileViewerSelecting([exportedURL])
                    }
                }

                Button(L10n.text(.diagSaveAs, lang)) {
                    exportDiagnostics()
                }
                .disabled(model.isExportingDiag)

                Button {
                    model.exportDiagnosticsOneClick()
                } label: {
                    Label(L10n.text(.diagExportDesktop, lang), systemImage: "square.and.arrow.up")
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isExportingDiag)
            }
        } header: {
            Text(L10n.text(.diagExportSection, lang))
        } footer: {
            Text(L10n.text(.diagExportNote, lang))
        }
    }

    private var activityLogSection: some View {
        Section {
            DisclosureGroup(L10n.text(.diagActivityLog, lang), isExpanded: $showActivityLog) {
                ActivityLogView(log: model.actionLog, emptyText: L10n.text(.instNoActions, lang), height: 220)
                    .padding(.top, 4)
            }
        }
    }

    private func exportDiagnostics() {
        let panel = NSSavePanel()
        panel.nameFieldStringValue = DiagnosticsManager.defaultDiagnosticsArchiveURL().lastPathComponent
        panel.allowedContentTypes = [UTType.gzip]
        if panel.runModal() == .OK, let outURL = panel.url {
            model.exportDiagnostics(to: outURL, revealInFinder: true)
        }
    }
}
