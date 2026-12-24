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

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            PageHeader(
                title: L10n.text(.diagTitle, lang),
                subtitle: L10n.text(.diagSubtitle, lang)
            ) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            Form {
                watchdogSection
                auxKCSection
                exportSection
                activityLogSection
            }
            .formStyle(.grouped)
            .onAppear {
                if !model.actionLog.isEmpty {
                    showActivityLog = true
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

    private var watchdogSection: some View {
        Section {
            if let st = model.runtimeStatus {
                LabeledContent(L10n.text(.diagWatchdogState, lang)) {
                    Text(watchdogLabel(st.bootWatchdog.state))
                        .foregroundColor(watchdogColor(st.bootWatchdog.state))
                }
                LabeledContent(L10n.text(.diagWatchdogFailCount, lang)) {
                    Text("\(st.bootWatchdog.failCount)")
                }
            }

            HStack(spacing: 10) {
                Button {
                    model.resetBootWatchdog()
                } label: {
                    Label(L10n.text(.diagResetWatchdog, lang), systemImage: "arrow.clockwise.circle.fill")
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isBusy)

                if model.isBusy {
                    ProgressView().controlSize(.small)
                }
                Spacer()
            }

            Text(L10n.text(.diagResetWatchdogNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)
        } header: {
            Text(L10n.text(.diagWatchdogSection, lang))
        }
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
            Text(L10n.text(.diagAuxKCNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            HStack(spacing: 12) {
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

                if model.isBusy {
                    ProgressView().controlSize(.small)
                }
                Spacer()
            }
        } header: {
            Text(L10n.text(.diagAuxKCSection, lang))
        }
    }

    // MARK: - Export

    private var exportSection: some View {
        Section {
            Text(L10n.text(.diagExportNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            HStack(spacing: 12) {
                Button {
                    model.exportDiagnosticsOneClick()
                } label: {
                    Label(L10n.text(.diagExportDesktop, lang), systemImage: "square.and.arrow.up")
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isExportingDiag)

                Button(L10n.text(.diagSaveAs, lang)) {
                    exportDiagnostics()
                }
                .disabled(model.isExportingDiag)

                if let exportedURL = model.lastExportedDiagURL {
                    Button(L10n.text(.commonRevealInFinder, lang)) {
                        NSWorkspace.shared.activateFileViewerSelecting([exportedURL])
                    }
                }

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
            Text(L10n.text(.diagExportSection, lang))
        }
    }

    private var activityLogSection: some View {
        Section {
            DisclosureGroup(L10n.text(.diagActivityLog, lang), isExpanded: $showActivityLog) {
                ScrollView {
                    Text(model.actionLog.isEmpty ? L10n.text(.instNoActions, lang) : model.actionLog)
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
                .frame(height: 200)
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
