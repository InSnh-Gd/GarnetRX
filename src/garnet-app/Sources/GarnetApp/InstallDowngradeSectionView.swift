// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Manual downgrade and external release package (.dmg / .app / payload) section
// for the Install & Updates page.

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct InstallDowngradeSectionView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showPrepareDowngradeConfirm = false
    @State private var showExternalInstallConfirm = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    private var sipBlocksGPUBundleRemoval: Bool {
        (model.preflight?.sip.filesystemProtectionsDisabled == false)
            && (model.installedBundleState?.anyProtectedBundlePresent == true)
    }

    var body: some View {
        Section {
            Text(L10n.text(.instDowngradeNote, lang))
                .foregroundStyle(.secondary)

            FileDropRow(
                systemImage: "opticaldiscdrive",
                message: L10n.text(.instExternalDrop, lang),
                buttonTitle: L10n.text(.instChooseExternal, lang),
                disabled: model.isBusy || model.isInspectingExternalPayload,
                onPick: pickExternalRelease,
                onDropURL: { model.inspectExternalInstaller(at: $0) }
            )

            if model.isInspectingExternalPayload {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.instInspectingExternal, lang))
                        .foregroundStyle(.secondary)
                }
            }

            if let info = model.externalPayloadInspection {
                externalInspectionCard(info)
            }

            StatusMessage(
                text: model.externalInstallMessage,
                failed: model.externalInstallFailed,
                inProgress: model.isInspectingExternalPayload
            )

            Divider()

            HStack(alignment: .center, spacing: 10) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(L10n.text(.instPrepare03xTitle, lang))
                        .fontWeight(.medium)
                    Text(L10n.text(.instPrepare03xBody, lang))
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button(L10n.text(.instPreviewChanges, lang)) {
                    model.runPrepareForDowngrade(dryRun: true)
                }
                .disabled(model.isBusy)

                Button(role: .destructive) {
                    showPrepareDowngradeConfirm = true
                } label: {
                    Label(L10n.text(.instPrepare03xAction, lang), systemImage: "arrow.down.doc")
                }
                .disabled(model.isBusy || sipBlocksGPUBundleRemoval)
            }

            StatusMessage(
                text: model.downgradePrepMessage,
                failed: model.downgradePrepFailed
            )
        } header: {
            Text(L10n.text(.instDowngradeSection, lang))
        }
        .confirmationDialog(
            L10n.text(.instPrepare03xConfirmTitle, lang),
            isPresented: $showPrepareDowngradeConfirm,
            titleVisibility: .visible
        ) {
            Button(L10n.text(.instPrepare03xAction, lang), role: .destructive) {
                model.runPrepareForDowngrade(dryRun: false)
            }
            Button(L10n.text(.commonCancel, lang), role: .cancel) {}
        } message: {
            Text(L10n.text(.instPrepare03xConfirmBody, lang))
        }
        .confirmationDialog(
            L10n.format(.instExternalConfirmTitle, lang, model.externalPayloadInspection?.garnetVersion ?? ""),
            isPresented: $showExternalInstallConfirm,
            titleVisibility: .visible
        ) {
            Button(L10n.text(.instExternalInstallAction, lang)) {
                model.runExternalInstall(dryRun: false)
            }
            Button(L10n.text(.commonCancel, lang), role: .cancel) {}
        } message: {
            Text(L10n.text(.instExternalConfirmBody, lang))
        }
    }

    @ViewBuilder
    private func externalInspectionCard(_ info: ExternalPayloadInspection) -> some View {
        let needsTrustAck = info.trustStatus.requiresExplicitTrustConfirmation
        let canRunExternal = !model.isBusy
            && !sipBlocksGPUBundleRemoval
            && (!needsTrustAck || model.externalPayloadTrustConfirmed)

        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 8) {
                Text("Garnet \(info.garnetVersion)")
                    .fontWeight(.semibold)
                Badge(text: siliconLabel(info.targetSilicon), color: .secondary)
                if info.isPre040Layout {
                    Badge(text: L10n.text(.instPre040Badge, lang), color: .orange)
                }
                Spacer()
                Button(L10n.text(.instClearSelection, lang)) {
                    model.clearExternalInstaller()
                }
                .buttonStyle(.borderless)
                .controlSize(.small)
                .disabled(model.isBusy)
            }

            Text(info.sourcePath)
                .font(.system(.callout, design: .monospaced))
                .foregroundStyle(.secondary)
                .lineLimit(1)
                .truncationMode(.middle)
                .textSelection(.enabled)

            if let warn = info.downgradeWarning {
                GarnetCallout(
                    kind: .warning,
                    title: warn,
                    systemImage: "arrow.uturn.down.circle"
                )
            }

            switch info.trustStatus {
            case .matchesPinnedRoot, .noPinnedRootInBuild:
                Label(L10n.text(.instExternalTrustMatched, lang), systemImage: "checkmark.seal.fill")
                    .font(.callout)
                    .foregroundStyle(.green)
            case .differentRootCA(let payloadSKID, let pinnedSKID):
                GarnetCallout(
                    kind: .warning,
                    title: L10n.text(.instExternalDiffCATitle, lang),
                    message: L10n.format(.instExternalDiffCABody, lang, payloadSKID, pinnedSKID),
                    systemImage: "key.radiowaves.forward"
                )
                Toggle(L10n.text(.instExternalTrustConfirmToggle, lang), isOn: $model.externalPayloadTrustConfirmed)
                    .disabled(model.isBusy)
            case .adHocOrUnsigned(let pinnedSKID):
                GarnetCallout(
                    kind: .warning,
                    title: L10n.text(.instExternalAdHocTitle, lang),
                    message: L10n.format(.instExternalAdHocBody, lang, pinnedSKID),
                    systemImage: "exclamationmark.shield"
                )
                Toggle(L10n.text(.instExternalTrustConfirmToggle, lang), isOn: $model.externalPayloadTrustConfirmed)
                    .disabled(model.isBusy)
            }

            if let ocURL = model.activeOpenCoreConfigURL {
                Toggle(
                    L10n.format(.instExternalSyncOCToggle, lang, ocURL.path),
                    isOn: $model.syncOpenCoreOnExternalInstall
                )
                .disabled(model.isBusy)
            } else {
                Label(L10n.text(.instExternalMountEFINote, lang), systemImage: "info.circle")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }

            if sipBlocksGPUBundleRemoval {
                Label(L10n.text(.instExternalUnlockSIPFirst, lang), systemImage: "lock.shield")
                    .font(.callout)
                    .foregroundStyle(.orange)
            }

            HStack(spacing: 10) {
                Spacer()
                Button {
                    model.runExternalInstall(dryRun: true)
                } label: {
                    Label(L10n.text(.instPreviewChanges, lang), systemImage: "doc.text.magnifyingglass")
                }
                .disabled(!canRunExternal)

                Button {
                    if info.downgradeWarning != nil || needsTrustAck {
                        showExternalInstallConfirm = true
                    } else {
                        model.runExternalInstall(dryRun: false)
                    }
                } label: {
                    Label(L10n.text(.instExternalInstallAction, lang), systemImage: "square.and.arrow.down")
                }
                .buttonStyle(.borderedProminent)
                .disabled(!canRunExternal)
            }
        }
        .padding(.vertical, 4)
    }

    private func pickExternalRelease() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.treatsFilePackagesAsDirectories = false
        var types: [UTType] = [.diskImage, .applicationBundle, .folder]
        if let dmgType = UTType(filenameExtension: "dmg"), !types.contains(dmgType) {
            types.append(dmgType)
        }
        panel.allowedContentTypes = types
        panel.prompt = L10n.text(.instChooseExternalPrompt, lang)
        if panel.runModal() == .OK, let url = panel.url {
            model.inspectExternalInstaller(at: url)
        }
    }

    private func siliconLabel(_ raw: String) -> String {
        ["navi48": "Navi 48", "navi44": "Navi 44", "rdna4": "RDNA 4"][raw] ?? raw
    }
}
