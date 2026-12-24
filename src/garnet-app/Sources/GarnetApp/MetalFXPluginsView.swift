// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

extension GarnetAppModel {
    func saveFXConfig(_ updated: FXConfig, statusNote: String) {
        do {
            try FXPluginManager.saveFXConfig(updated)
            self.fxConfig = updated
            self.fxActionFailed = false
            self.fxActionMessage = statusNote
        } catch {
            self.fxActionFailed = true
            self.fxActionMessage = t(.fxMsgSaveFailed, "\(error)")
        }
    }

    func updateGlobalFXSelection(
        upscaler: FXUpscalerBackend,
        framegen: FXFrameGenBackend,
        pluginId: String?
    ) {
        var next = fxConfig
        next.upscaler = upscaler
        next.framegen = framegen
        next.pluginId = (pluginId?.isEmpty == false) ? pluginId : nil
        saveFXConfig(next, statusNote: t(.fxMsgSavedDefaults))
    }

    func setFXAppOverride(
        appKey: String,
        upscaler: FXUpscalerBackend,
        framegen: FXFrameGenBackend,
        pluginId: String?
    ) {
        let trimmed = appKey.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            fxActionFailed = true
            fxActionMessage = t(.fxMsgEnterKey)
            return
        }
        var next = fxConfig
        next.appOverrides[trimmed] = FXAppOverride(
            upscaler: upscaler,
            framegen: framegen,
            pluginId: (pluginId?.isEmpty == false) ? pluginId : nil
        )
        saveFXConfig(next, statusNote: t(.fxMsgOverrideSaved, trimmed))
    }

    func removeFXAppOverride(appKey: String) {
        var next = fxConfig
        next.appOverrides.removeValue(forKey: appKey)
        saveFXConfig(next, statusNote: t(.fxMsgOverrideRemoved, appKey))
    }

    func importFXPlugin(from sourceURL: URL) {
        isBusy = true
        fxActionMessage = ""
        let cliURL = Self.locateBundledCLI()
        Task { [weak self] in
            let outcome: Result<FXInstalledPlugin, Error> = await Task.detached {
                do {
                    let installed = try FXPluginManager.installPlugin(
                        from: sourceURL,
                        trustQuarantine: false,
                        cliExecutable: cliURL
                    )
                    return .success(installed)
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let installed):
                if let p = installed.probe {
                    self.fxProbeResults[installed.manifest.pluginId] = p
                }
                self.installedFXPlugins = FXPluginManager.listInstalledPlugins()
                self.fxActionFailed = false
                self.fxActionMessage = self.t(.fxMsgInstalled, installed.manifest.displayName)
            case .failure(let err):
                if let fxErr = err as? FXPluginError,
                   case .quarantineConfirmationRequired(let inspection) = fxErr {
                    self.pendingQuarantineSourceURL = sourceURL
                    self.pendingQuarantineInspection = inspection
                } else {
                    self.fxActionFailed = true
                    self.fxActionMessage = self.t(.fxMsgImportFailed, "\(err)")
                }
            }
        }
    }

    func confirmTrustAndInstallQuarantinedPlugin() {
        guard let sourceURL = pendingQuarantineSourceURL else { return }
        pendingQuarantineInspection = nil
        pendingQuarantineSourceURL = nil
        isBusy = true
        let cliURL = Self.locateBundledCLI()

        Task { [weak self] in
            let outcome: Result<FXInstalledPlugin, Error> = await Task.detached {
                do {
                    let installed = try FXPluginManager.installPlugin(
                        from: sourceURL,
                        trustQuarantine: true,
                        cliExecutable: cliURL
                    )
                    return .success(installed)
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let installed):
                if let p = installed.probe {
                    self.fxProbeResults[installed.manifest.pluginId] = p
                }
                self.installedFXPlugins = FXPluginManager.listInstalledPlugins()
                self.fxActionFailed = false
                self.fxActionMessage = self.t(.fxMsgTrustedInstalled, installed.manifest.displayName)
            case .failure(let err):
                self.fxActionFailed = true
                self.fxActionMessage = self.t(.fxMsgTrustedFailed, "\(err)")
            }
        }
    }

    func cancelQuarantineConfirmation() {
        pendingQuarantineInspection = nil
        pendingQuarantineSourceURL = nil
    }

    func reprobeFXPlugin(_ plugin: FXInstalledPlugin) {
        guard let cliURL = Self.locateBundledCLI() else {
            fxActionFailed = true
            fxActionMessage = t(.fxMsgCLIMissing)
            return
        }
        isBusy = true
        let bundleURL = URL(fileURLWithPath: plugin.bundlePath)
        let pid = plugin.manifest.pluginId
        Task { [weak self] in
            let probe = await Task.detached {
                FXPluginManager.probeSubprocess(at: bundleURL, cliExecutable: cliURL)
            }.value
            guard let self else { return }
            self.isBusy = false
            self.fxProbeResults[pid] = probe
            self.fxActionFailed = !probe.ok
            if probe.ok {
                self.fxActionMessage = self.t(.fxMsgVerified, probe.displayName, probe.version)
            } else {
                self.fxActionMessage = self.t(.fxMsgCheckFailed, pid, probe.error ?? L10n.text(.commonUnknown, self.resolvedLanguage))
            }
        }
    }

    func removeFXPlugin(_ plugin: FXInstalledPlugin) {
        let pid = plugin.manifest.pluginId
        do {
            try FXPluginManager.removePlugin(id: pid)
            self.fxProbeResults.removeValue(forKey: pid)
            if self.fxConfig.pluginId == pid {
                var next = self.fxConfig
                next.pluginId = nil
                if next.framegen == .plugin {
                    next.framegen = .auto
                }
                try? FXPluginManager.saveFXConfig(next)
                self.fxConfig = next
            }
            self.installedFXPlugins = FXPluginManager.listInstalledPlugins()
            self.fxActionFailed = false
            self.fxActionMessage = t(.fxMsgRemoved, plugin.manifest.displayName)
        } catch {
            self.fxActionFailed = true
            self.fxActionMessage = t(.fxMsgRemoveFailed, pid, "\(error)")
        }
    }
}

/// Global MetalFX defaults, per-app overrides, and external `.garnetfx` plugins.
struct MetalFXPluginsView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showNewOverrideSheet = false
    @State private var newAppKey: String = ""
    @State private var newAppUpscaler: FXUpscalerBackend = .auto
    @State private var newAppFrameGen: FXFrameGenBackend = .auto
    @State private var newAppPluginId: String = ""

    /// Per-app overrides pick an active backend; "Off" is a global choice only.
    private let overrideUpscalerChoices: [FXUpscalerBackend] = [.auto, .fsr3, .apple]
    /// Global choices include Off so a config that already disables upscaling is shown as it is.
    private let globalUpscalerChoices: [FXUpscalerBackend] = [.auto, .fsr3, .apple, .off]

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        Form {
            globalSection
            overridesSection
            pluginsSection
        }
        .formStyle(.grouped)
        .sheet(
            isPresented: Binding(
                get: { model.pendingQuarantineInspection != nil },
                set: { if !$0 { model.cancelQuarantineConfirmation() } }
            )
        ) {
            if let inspection = model.pendingQuarantineInspection {
                quarantineSheet(inspection)
            }
        }
        .sheet(isPresented: $showNewOverrideSheet) {
            newOverrideSheet
        }
    }

    // MARK: - Global defaults

    private var globalSection: some View {
        Section {
            Picker(
                L10n.text(.fxUpscaler, lang),
                selection: Binding(
                    get: { model.fxConfig.upscaler },
                    set: { model.updateGlobalFXSelection(upscaler: $0, framegen: model.fxConfig.framegen, pluginId: model.fxConfig.pluginId) }
                )
            ) {
                ForEach(globalUpscalerChoices, id: \.self) { backend in
                    Text(L10n.fxUpscaler(backend, lang)).tag(backend)
                }
            }
            .disabled(model.isBusy)

            Picker(
                L10n.text(.fxFrameGeneration, lang),
                selection: Binding(
                    get: { model.fxConfig.framegen },
                    set: { newFG in
                        let pid = (newFG == .plugin && model.fxConfig.pluginId == nil)
                            ? model.installedFXPlugins.first?.manifest.pluginId
                            : model.fxConfig.pluginId
                        model.updateGlobalFXSelection(upscaler: model.fxConfig.upscaler, framegen: newFG, pluginId: pid)
                    }
                )
            ) {
                ForEach(FXFrameGenBackend.allCases, id: \.self) { backend in
                    Text(L10n.fxFrameGen(backend, lang)).tag(backend)
                }
            }
            .disabled(model.isBusy)

            if model.fxConfig.framegen == .plugin || !model.installedFXPlugins.isEmpty {
                Picker(
                    L10n.text(.fxExternalPlugin, lang),
                    selection: Binding(
                        get: { model.fxConfig.pluginId ?? "" },
                        set: { pid in
                            model.updateGlobalFXSelection(
                                upscaler: model.fxConfig.upscaler,
                                framegen: model.fxConfig.framegen,
                                pluginId: pid.isEmpty ? nil : pid
                            )
                        }
                    )
                ) {
                    Text(L10n.text(.commonNone, lang)).tag("")
                    ForEach(model.installedFXPlugins) { plugin in
                        Text("\(plugin.manifest.displayName) (\(plugin.manifest.pluginId))")
                            .tag(plugin.manifest.pluginId)
                    }
                }
                .disabled(model.isBusy)
            }

            StatusMessage(text: model.fxActionMessage, failed: model.fxActionFailed)
        } header: {
            Text(L10n.text(.fxGlobalSection, lang))
        } footer: {
            Text(L10n.text(.fxAppliesNote, lang))
        }
    }

    // MARK: - Per-app overrides

    private var overridesSection: some View {
        Section {
            let sortedKeys = model.fxConfig.appOverrides.keys.sorted()
            if sortedKeys.isEmpty {
                Text(L10n.text(.fxNoOverrides, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(sortedKeys, id: \.self) { key in
                    if let ov = model.fxConfig.appOverrides[key] {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(key)
                                    .fontWeight(.medium)
                                let uLabel = L10n.fxUpscaler(ov.upscaler ?? model.fxConfig.upscaler, lang)
                                let fLabel = L10n.fxFrameGen(ov.framegen ?? model.fxConfig.framegen, lang)
                                let pSuffix = ov.pluginId.map { L10n.format(.fxPluginSummarySuffix, lang, $0) } ?? ""
                                Text(L10n.format(.fxUpscalerSummary, lang, uLabel, fLabel, pSuffix))
                                    .font(.callout)
                                    .foregroundStyle(.secondary)
                            }
                            Spacer()
                            Button(L10n.text(.fxRemoveOverride, lang), role: .destructive) {
                                model.removeFXAppOverride(appKey: key)
                            }
                            .buttonStyle(.borderless)
                            .disabled(model.isBusy)
                        }
                    }
                }
            }

            HStack {
                Spacer()
                Button {
                    newAppKey = ""
                    newAppUpscaler = .auto
                    newAppFrameGen = .auto
                    newAppPluginId = ""
                    showNewOverrideSheet = true
                } label: {
                    Label(L10n.text(.fxAddOverride, lang), systemImage: "plus")
                }
                .disabled(model.isBusy)
            }
        } header: {
            Text(L10n.text(.fxOverridesSection, lang))
        }
    }

    private var newOverrideSheet: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(L10n.text(.fxAddOverrideTitle, lang))
                .font(.title3.weight(.semibold))

            Form {
                TextField(L10n.text(.fxOverrideApp, lang), text: $newAppKey, prompt: Text(L10n.text(.fxKeyField, lang)))

                Picker(L10n.text(.fxUpscaler, lang), selection: $newAppUpscaler) {
                    ForEach(overrideUpscalerChoices, id: \.self) { u in
                        Text(L10n.fxUpscaler(u, lang)).tag(u)
                    }
                }

                Picker(L10n.text(.fxFrameGeneration, lang), selection: $newAppFrameGen) {
                    ForEach(FXFrameGenBackend.allCases, id: \.self) { f in
                        Text(L10n.fxFrameGen(f, lang)).tag(f)
                    }
                }

                if newAppFrameGen == .plugin && !model.installedFXPlugins.isEmpty {
                    Picker(L10n.text(.fxOverridePlugin, lang), selection: $newAppPluginId) {
                        Text(L10n.text(.fxUseGlobalFirst, lang)).tag("")
                        ForEach(model.installedFXPlugins) { plugin in
                            Text(plugin.manifest.displayName).tag(plugin.manifest.pluginId)
                        }
                    }
                    .help(L10n.text(.fxUseGlobalFirstNote, lang))
                }
            }
            .formStyle(.grouped)

            HStack {
                Spacer()
                Button(L10n.text(.commonCancel, lang)) {
                    showNewOverrideSheet = false
                }
                .keyboardShortcut(.cancelAction)
                Button(L10n.text(.fxSaveOverride, lang)) {
                    let pid = newAppFrameGen == .plugin
                        ? (newAppPluginId.isEmpty ? model.installedFXPlugins.first?.manifest.pluginId : newAppPluginId)
                        : nil
                    model.setFXAppOverride(
                        appKey: newAppKey,
                        upscaler: newAppUpscaler,
                        framegen: newAppFrameGen,
                        pluginId: pid
                    )
                    newAppKey = ""
                    showNewOverrideSheet = false
                }
                .keyboardShortcut(.defaultAction)
                .buttonStyle(.borderedProminent)
                .disabled(model.isBusy || newAppKey.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }
        }
        .padding(20)
        .frame(width: 480)
    }

    // MARK: - External plugins

    private var pluginsSection: some View {
        Section {
            FileDropRow(
                systemImage: "puzzlepiece.extension",
                message: L10n.text(.fxPluginDrop, lang),
                buttonTitle: L10n.text(.fxImportPlugin, lang),
                disabled: model.isBusy,
                onPick: { pickPluginPanel() },
                onDropURL: { url in model.importFXPlugin(from: url) }
            )

            if model.installedFXPlugins.isEmpty {
                Text(L10n.text(.fxNoPlugins, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(model.installedFXPlugins) { plugin in
                    pluginCard(plugin)
                }
            }
        } header: {
            Text(L10n.text(.fxPluginsSection, lang))
        }
    }

    @ViewBuilder
    private func pluginCard(_ plugin: FXInstalledPlugin) -> some View {
        let probe = model.fxProbeResults[plugin.manifest.pluginId]
        let caps = (probe?.ok == true && !probe!.capabilities.isEmpty) ? probe!.capabilities : plugin.manifest.capabilities
        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .top) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("\(plugin.manifest.displayName) v\(plugin.manifest.version)")
                        .font(.headline)
                    Text(plugin.manifest.vendor)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                compatibilityBadgeView(plugin.signature.compatibilityBadge)
            }

            HStack(spacing: 6) {
                ForEach(caps, id: \.self) { cap in
                    Badge(text: capLabel(cap), color: .accentColor)
                }
                if plugin.hasQuarantine {
                    Badge(text: L10n.text(.fxQuarantined, lang), color: .red, systemImage: "exclamationmark.shield.fill")
                }
            }

            if let p = probe {
                StatusMessage(
                    text: p.ok
                        ? L10n.text(.fxPluginVerified, lang)
                        : L10n.format(.fxPluginCheckFailed, lang, p.error ?? L10n.text(.commonUnknown, lang)),
                    failed: !p.ok
                )
            }

            DisclosureGroup(L10n.text(.fxSigningDetails, lang)) {
                VStack(alignment: .leading, spacing: 3) {
                    Text(L10n.format(.fxPluginId, lang, plugin.manifest.pluginId))
                    Text(L10n.format(.fxPluginSha, lang, plugin.manifest.sha256))
                    Text(L10n.format(.fxPluginSigning, lang, plugin.signature.authority))
                    if let p = probe, p.ok {
                        Text(L10n.format(.fxPluginFeatures, lang, String(p.requiredHostFeatures, radix: 16)))
                    }
                }
                .font(.system(.callout, design: .monospaced))
                .foregroundStyle(.secondary)
                .textSelection(.enabled)
                .padding(.top, 2)
            }

            HStack {
                Spacer()
                Button(L10n.text(.fxRemovePlugin, lang), role: .destructive) {
                    model.removeFXPlugin(plugin)
                }
                .disabled(model.isBusy)

                Button(L10n.text(.fxCheckPlugin, lang)) {
                    model.reprobeFXPlugin(plugin)
                }
                .disabled(model.isBusy)
            }
        }
        .padding(.vertical, 4)
    }

    private func compatibilityBadgeView(_ badge: FXPluginCompatibilityBadge) -> some View {
        let isAllApps = (badge == .allAppsAMFIAnchor)
        return Badge(text: compatibilityLabel(badge), color: isAllApps ? .green : .orange)
    }

    private func compatibilityLabel(_ badge: FXPluginCompatibilityBadge) -> String {
        switch badge {
        case .allAppsAMFIAnchor: return L10n.text(.fxCompatAllApps, lang)
        case .nonLVAppsOnly: return L10n.text(.fxCompatNonLV, lang)
        }
    }

    private func capLabel(_ cap: String) -> String {
        switch cap {
        case "engine_assisted": return L10n.text(.fxCapEngineAssisted, lang)
        case "color_only": return L10n.text(.fxCapColorOnly, lang)
        case "multi_frame": return L10n.text(.fxCapMultiFrame, lang)
        case "fp16_hdr": return "FP16 HDR"
        case "bgra8_sdr": return "BGRA8 SDR"
        case "bgr10a2_hdr10": return "BGR10A2 HDR10"
        default: return cap
        }
    }

    private func quarantineSheet(_ inspection: FXPluginStaticInspection) -> some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack(spacing: 10) {
                Image(systemName: "exclamationmark.shield.fill")
                    .font(.title2)
                    .foregroundStyle(.orange)
                Text(L10n.text(.fxTrustTitle, lang))
                    .font(.title3.weight(.semibold))
            }

            Text(L10n.text(.fxTrustBody, lang))
                .foregroundStyle(.secondary)

            Form {
                LabeledContent(L10n.text(.fxTrustSource, lang)) {
                    Text(inspection.sourcePath)
                        .lineLimit(2)
                        .truncationMode(.middle)
                        .textSelection(.enabled)
                }
                LabeledContent("SHA-256") {
                    Text(inspection.sha256)
                        .font(.system(.callout, design: .monospaced))
                        .lineLimit(2)
                        .textSelection(.enabled)
                }
                LabeledContent(L10n.text(.fxTrustIdentity, lang)) {
                    Text(inspection.signature.authority)
                }
                LabeledContent(L10n.text(.fxTrustCompatibility, lang)) {
                    Text(compatibilityLabel(inspection.signature.compatibilityBadge))
                }
                LabeledContent(L10n.text(.fxTrustBinary, lang)) {
                    Text(inspection.machO.detail)
                }
            }
            .formStyle(.grouped)
            .frame(minHeight: 220)

            Text(L10n.text(.fxTrustNote, lang))
                .font(.callout)
                .foregroundStyle(.secondary)

            HStack {
                Spacer()
                Button(L10n.text(.commonCancel, lang)) {
                    model.cancelQuarantineConfirmation()
                }
                .keyboardShortcut(.cancelAction)
                Button(L10n.text(.fxTrustInstall, lang)) {
                    model.confirmTrustAndInstallQuarantinedPlugin()
                }
                .buttonStyle(.borderedProminent)
            }
        }
        .padding(20)
        .frame(width: 560)
    }

    private func pickPluginPanel() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.message = L10n.text(.fxPickMessage, lang)
        panel.prompt = L10n.text(.fxPickPrompt, lang)
        if panel.runModal() == .OK, let url = panel.url {
            model.importFXPlugin(from: url)
        }
    }
}
