// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

/// One page, three focused tabs: Vulkan routing, Zink OpenGL 4.6, and Wine/CrossOver bottles.
struct VulkanRoutingView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var tab: VulkanTab = .vulkan
    @State private var showVulkanDetails = false
    @State private var showOpenGLDetails = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    private static let runtimeGridColumns = [GridItem(.adaptive(minimum: 170), alignment: .leading)]

    enum VulkanTab: String, CaseIterable, Identifiable {
        case vulkan
        case openGL
        case wine

        var id: String { rawValue }

        var titleKey: L10nKey {
            switch self {
            case .vulkan: return .vkTabVulkan
            case .openGL: return .vkTabOpenGL
            case .wine: return .vkTabWine
            }
        }
    }

    var body: some View {
        VStack(spacing: 0) {
            Picker(L10n.text(.sectionVulkan, lang), selection: $tab) {
                ForEach(VulkanTab.allCases) { t in
                    Text(L10n.text(t.titleKey, lang)).tag(t)
                }
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .frame(maxWidth: 420)
            .padding(.horizontal, 20)
            .padding(.top, 12)
            .padding(.bottom, 4)

            Form {
                if let advisory = model.vulkanStatus?.steamRestartAdvisory {
                    Section {
                        GarnetCallout(kind: .warning, title: L10n.text(.vkSteamRestart, lang), message: advisory)
                    }
                }

                switch tab {
                case .vulkan:
                    vulkanRoutingSection
                    presentationSection
                    optOutSection
                    installedAppsSection
                case .openGL:
                    openGLSection
                    allowlistSection
                    fallbackSection
                case .wine:
                    wineSection
                }
            }
            .formStyle(.grouped)
        }
    }

    // MARK: - Vulkan

    private var vulkanRoutingSection: some View {
        Section {
            let isEnabled = model.vulkanStatus?.globalRoutingEnabled ?? false
            Toggle(
                L10n.text(.vkRouteToggle, lang),
                isOn: Binding(
                    get: { isEnabled },
                    set: { model.setVulkanGlobalRoutingEnabled($0) }
                )
            )
            .disabled(model.isBusy)
            .help(L10n.text(.vkRouteNote, lang))

            if let st = model.vulkanStatus {
                let ready = st.icdManifestInstalled && st.icdManifestValid && st.loaderInstalled && st.mvkBridgeInstalled
                Label(
                    vulkanStatusSummary(st, ready: ready),
                    systemImage: ready ? "checkmark.circle.fill" : "exclamationmark.triangle.fill"
                )
                .foregroundStyle(ready ? Color.green : Color.orange)

                DisclosureGroup(L10n.text(.vkRuntimeDetails, lang), isExpanded: $showVulkanDetails) {
                    LazyVGrid(columns: Self.runtimeGridColumns, alignment: .leading, spacing: 6) {
                        componentBadge(L10n.text(.vkPillIcdManifest, lang), ok: st.icdManifestInstalled && st.icdManifestValid)
                        componentBadge("libvulkan.1.dylib", ok: st.loaderInstalled)
                        componentBadge(L10n.text(.vkPillMvkBridge, lang), ok: st.mvkBridgeInstalled)
                        componentBadge(L10n.text(.vkPillSessionEnv, lang), ok: st.sessionEnv.isRoutingActive)
                    }
                    if let api = st.icdManifestAPIVersion {
                        Text(L10n.format(.vkApiLaunchAgent, lang, api, st.launchAgentInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang)))
                            .foregroundStyle(.secondary)
                    }
                }
            }

            StatusMessage(text: model.vulkanActionMessage, failed: model.vulkanActionFailed)
        } header: {
            Text(L10n.text(.vkRoutingSection, lang))
        }
    }

    private var presentationSection: some View {
        Section {
            Picker(L10n.text(.vkPresentMode, lang), selection: $model.selectedVulkanWSIMode) {
                ForEach(VulkanWSIPresentMode.allCases, id: \.self) { mode in
                    Text(L10n.wsiMode(mode, lang)).tag(mode)
                }
            }
            .disabled(model.isBusy)

            HStack(alignment: .center, spacing: 8) {
                if model.selectedVulkanWSIMode.isExperimental {
                    Badge(text: L10n.text(.commonExperimental, lang), color: .orange)
                }
                Text(wsiModeDescription(model.selectedVulkanWSIMode))
                    .foregroundStyle(.secondary)
            }

            if model.selectedVulkanWSIMode.isExperimental {
                Label(L10n.text(.vkExperimentalNote, lang), systemImage: "exclamationmark.triangle.fill")
                    .font(.callout)
                    .foregroundStyle(.orange)
            }

            HStack {
                Spacer()
                Button(L10n.text(.vkApplyPresentMode, lang)) {
                    model.applyVulkanWSIMode(model.selectedVulkanWSIMode)
                }
                .disabled(model.isBusy || model.selectedVulkanWSIMode == model.vulkanStatus?.wsiPresentMode)
            }
        } header: {
            Text(L10n.text(.vkPresentationSection, lang))
        }
    }

    private var optOutSection: some View {
        Section {
            FileDropRow(
                systemImage: "hand.raised.circle",
                message: L10n.text(.vkOptOutDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                manualEntry: FileDropManualEntry(
                    buttonTitle: L10n.text(.commonEnterManually, lang),
                    placeholder: L10n.text(.vkOptOutField, lang),
                    addTitle: L10n.text(.vkAddOptOut, lang),
                    onAdd: { model.addVulkanDenylistTarget($0) }
                ),
                onPick: pickAppForDenylist,
                onDropURL: { model.addVulkanDenylistTarget($0.path) }
            )
            .help(L10n.text(.vkOptOutNote, lang))

            let entries = model.vulkanStatus?.denylistEntries ?? []
            if entries.isEmpty {
                Text(L10n.text(.vkNoOptOut, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(entries) { entry in
                    entryRow(
                        label: entry.displayLabel,
                        path: entry.executablePath,
                        removeTitle: L10n.text(.vkRemoveOptOut, lang),
                        onRemove: { model.removeVulkanDenylistEntry(entry) }
                    )
                }
            }
        } header: {
            Text(L10n.text(.vkOptOutSection, lang))
        }
    }

    private var installedAppsSection: some View {
        Section {
            HStack {
                if model.isScanningVulkanApps {
                    ProgressView()
                        .controlSize(.small)
                }
                Spacer()
                Button {
                    model.scanVulkanApps()
                } label: {
                    Label(L10n.text(.vkScanApps, lang), systemImage: "magnifyingglass")
                }
                .disabled(model.isBusy || model.isScanningVulkanApps)
                .help(L10n.text(.vkScanNote, lang))
            }

            if let scan = model.vulkanScanReport {
                if scan.apps.isEmpty {
                    Text(L10n.text(.vkNoAppsFound, lang))
                        .foregroundStyle(.secondary)
                } else {
                    ForEach(scan.apps) { app in
                        VStack(alignment: .leading, spacing: 4) {
                            HStack {
                                Text(app.name)
                                    .fontWeight(.medium)
                                Badge(text: categoryLabel(app.category), color: categoryColor(app.category))
                                    .help(app.category.displayName)
                                Spacer()
                                if app.category == .cat1LibVulkan || app.category == .cat15LibVulkanPath {
                                    if app.isDenylisted {
                                        Text(L10n.text(.vkUsingMoltenVK, lang))
                                            .foregroundStyle(.orange)
                                    } else {
                                        Button(L10n.text(.vkUseMoltenVK, lang)) {
                                            model.addVulkanDenylistTarget(app.appPath)
                                        }
                                        .controlSize(.small)
                                        .disabled(model.isBusy)
                                    }
                                }
                            }
                            Text(app.routingSummary)
                                .font(.callout)
                                .foregroundStyle(.secondary)
                            Text(app.appPath)
                                .font(.callout)
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                        .padding(.vertical, 2)
                    }
                }
            }
        } header: {
            Text(L10n.text(.vkInstalledAppsSection, lang))
        }
    }

    // MARK: - OpenGL

    private var openGLSection: some View {
        Section {
            let glEnabled = model.openglStatus?.enabled ?? false
            let lwjglEnabled = model.openglStatus?.globalLWJGLEnabled ?? false
            let glMode = model.openglStatus?.routingMode ?? .whitelist

            Toggle(
                L10n.text(.glEnable, lang),
                isOn: Binding(
                    get: { glEnabled },
                    set: { model.setOpenGLEnabled($0) }
                )
            )
            .disabled(model.isBusy)

            Picker(L10n.text(.glRoutingMode, lang), selection: Binding<OpenGLRoutingMode>(
                get: { glMode },
                set: { model.setOpenGLRoutingMode($0) }
            )) {
                Text(L10n.text(.glWhitelistMode, lang)).tag(OpenGLRoutingMode.whitelist)
                Text(L10n.text(.glDenylistMode, lang)).tag(OpenGLRoutingMode.denylist)
            }
            .disabled(model.isBusy)
            .help(glMode == .whitelist ? L10n.text(.glWhitelistNote, lang) : L10n.text(.glDenylistNote, lang))

            Toggle(
                L10n.text(.glLwjgl, lang),
                isOn: Binding(
                    get: { lwjglEnabled },
                    set: { model.setOpenGLGlobalLWJGLEnabled($0) }
                )
            )
            .disabled(model.isBusy)
            .help(L10n.text(.glLwjglNote, lang))

            HStack(spacing: 10) {
                if model.isRunningOpenGLSelfTest {
                    ProgressView()
                        .controlSize(.small)
                }
                Spacer()
                Button {
                    model.copyMinecraftJVMArgs()
                } label: {
                    Label(L10n.text(.glCopyJvmArgs, lang), systemImage: "doc.on.doc")
                }
                .disabled(model.isBusy)

                Button {
                    model.runOpenGLSelfTest(onscreen: false)
                } label: {
                    Label(L10n.text(.glRunCheck, lang), systemImage: "checkmark.shield")
                }
                .disabled(model.isBusy || model.isRunningOpenGLSelfTest)
            }

            if let testRes = model.openglSelfTestResult {
                VStack(alignment: .leading, spacing: 2) {
                    StatusMessage(text: testRes.summary, failed: !testRes.passed)
                    Group {
                        if let ver = testRes.glVersion {
                            Text(L10n.format(.glVersion, lang, ver))
                        }
                        if let rend = testRes.glRenderer {
                            Text(L10n.format(.glRenderer, lang, rend))
                        }
                        Text(L10n.format(.glComputeResult, lang, testRes.computePassed ? L10n.text(.commonPass, lang) : L10n.text(.commonFail, lang), testRes.ssboPassed ? L10n.text(.commonPass, lang) : L10n.text(.commonFail, lang)))
                    }
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
                }
            }

            DisclosureGroup(L10n.text(.glRuntimeDetails, lang), isExpanded: $showOpenGLDetails) {
                if let gl = model.openglStatus {
                    LazyVGrid(columns: Self.runtimeGridColumns, alignment: .leading, spacing: 6) {
                        componentBadge("GarnetZinkGLDriver", ok: gl.zinkBundleInstalled)
                        componentBadge("libEGL.1", ok: gl.eglInstalled)
                        componentBadge("Gallium Zink", ok: gl.galliumInstalled)
                        componentBadge("libGLESv2.2", ok: gl.glesv2Installed)
                        componentBadge("libGLzink", ok: gl.glZinkShimInstalled)
                        componentBadge("GLFW 3.4", ok: gl.glfwInstalled)
                        componentBadge("Win64 WGL", ok: gl.win64WGLInstalled && gl.win64ManifestValid)
                    }
                    Text(L10n.format(
                        .glModeCaption,
                        lang,
                        routingModeLabel(gl.routingMode),
                        gl.launchAgentInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang),
                        gl.sessionEnv.garnetGLZink ?? L10n.text(.commonNone, lang),
                        gl.sessionEnv.hasGarnetLWJGLTokens ? L10n.text(.commonActive, lang) : L10n.text(.commonOff, lang)
                    ))
                    .foregroundStyle(.secondary)
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(L10n.text(.glJvmArguments, lang))
                        .fontWeight(.semibold)
                    Text(OpenGLRoutingManager.minecraftArgs())
                        .font(.system(.callout, design: .monospaced))
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                }
            }

            StatusMessage(text: model.openglActionMessage, failed: model.openglActionFailed)
        } header: {
            Text(L10n.text(.glSection, lang))
        }
    }

    private var allowlistSection: some View {
        Section {
            FileDropRow(
                systemImage: "checkmark.seal",
                message: L10n.text(.glAllowlistDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                manualEntry: FileDropManualEntry(
                    buttonTitle: L10n.text(.commonEnterManually, lang),
                    placeholder: L10n.text(.glAllowlistField, lang),
                    addTitle: L10n.text(.glAddAllowlist, lang),
                    onAdd: { model.addOpenGLWhitelistTarget($0) }
                ),
                onPick: pickAppForOpenGLWhitelist,
                onDropURL: { model.addOpenGLWhitelistTarget($0.path) }
            )
            .help(L10n.text(.glAllowlistNote, lang))

            let allowEntries = model.openglStatus?.whitelistEntries ?? []
            if allowEntries.isEmpty {
                Text(L10n.text(.glNoAllowlist, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(allowEntries) { entry in
                    HStack(alignment: .center, spacing: 8) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(entry.displayLabel)
                                .fontWeight(.medium)
                            if !entry.executablePath.isEmpty {
                                Text(entry.executablePath)
                                    .font(.callout)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                            }
                        }
                        Spacer()
                        if entry.addedAt == "built-in" {
                            Badge(text: L10n.text(.commonBuiltIn, lang), color: .secondary)
                        } else {
                            Button(L10n.text(.glRemove, lang), role: .destructive) {
                                model.removeOpenGLWhitelistEntry(entry)
                            }
                            .buttonStyle(.borderless)
                            .disabled(model.isBusy)
                        }
                    }
                }
            }
        } header: {
            Text(L10n.text(.glAllowlistSection, lang))
        }
    }

    private var fallbackSection: some View {
        Section {
            FileDropRow(
                systemImage: "hand.raised.circle",
                message: L10n.text(.glDenylistDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                manualEntry: FileDropManualEntry(
                    buttonTitle: L10n.text(.commonEnterManually, lang),
                    placeholder: L10n.text(.glAllowlistField, lang),
                    addTitle: L10n.text(.glAddFallback, lang),
                    onAdd: { model.addOpenGLDenylistTarget($0) }
                ),
                onPick: pickAppForOpenGLDenylist,
                onDropURL: { model.addOpenGLDenylistTarget($0.path) }
            )
            .help(L10n.text(.glFallbackNote, lang))

            let glEntries = model.openglStatus?.denylistEntries ?? []
            if glEntries.isEmpty {
                Text(L10n.text(.glNoFallback, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(glEntries) { entry in
                    entryRow(
                        label: entry.displayLabel,
                        path: entry.executablePath,
                        removeTitle: L10n.text(.glRemoveFallback, lang),
                        onRemove: { model.removeOpenGLDenylistEntry(entry) }
                    )
                }
            }
        } header: {
            Text(L10n.text(.glFallbackSection, lang))
        }
    }

    // MARK: - Wine

    private var wineSection: some View {
        Section {
            let bottles = model.vulkanStatus?.bottles ?? []
            let win64Ready = (model.openglStatus?.win64WGLInstalled == true) && (model.openglStatus?.win64ManifestValid == true)
            if bottles.isEmpty {
                Text(L10n.text(.wineNoBottles, lang))
                    .foregroundStyle(.secondary)
            } else {
                ForEach(bottles) { bottle in
                    VStack(alignment: .leading, spacing: 4) {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(bottle.name)
                                    .fontWeight(.medium)
                                let strategyLabel = (bottle.activeStrategy ?? bottle.recommendedStrategy).displayName
                                Text("\(engineLabel(bottle.engine)) · \(strategyLabel)")
                                    .font(.callout)
                                    .foregroundStyle(.secondary)
                            }
                            Spacer()
                            if bottle.opengl46Enabled {
                                Badge(text: L10n.text(.vkTabOpenGL, lang), color: .blue)
                            }
                            if bottle.enabled {
                                Badge(text: L10n.text(.commonActive, lang), color: .green)
                                Button(L10n.text(.wineUndoOverride, lang), role: .destructive) {
                                    model.undoVulkanBottle(bottle)
                                }
                                .controlSize(.small)
                                .disabled(model.isBusy)
                            } else {
                                Button(L10n.text(.wineEnableDirect, lang)) {
                                    model.enableVulkanBottle(bottle)
                                }
                                .buttonStyle(.borderedProminent)
                                .controlSize(.small)
                                .disabled(model.isBusy)
                            }
                        }
                        Toggle(
                            L10n.text(.wineWindowsGL, lang),
                            isOn: Binding(
                                get: { bottle.opengl46Enabled },
                                set: { model.setVulkanBottleOpenGL46(bottle, enabled: $0) }
                            )
                        )
                        .disabled(model.isBusy || (!bottle.opengl46Enabled && !win64Ready))
                        Text(bottle.detail)
                            .font(.callout)
                            .foregroundStyle(.secondary)
                    }
                    .padding(.vertical, 2)
                }
            }
        } header: {
            Text(L10n.text(.wineSection, lang))
        }
    }

    // MARK: - Helpers

    private func entryRow(label: String, path: String, removeTitle: String, onRemove: @escaping () -> Void) -> some View {
        HStack(alignment: .center, spacing: 8) {
            VStack(alignment: .leading, spacing: 2) {
                Text(label)
                    .fontWeight(.medium)
                if !path.isEmpty {
                    Text(path)
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                        .truncationMode(.middle)
                }
            }
            Spacer()
            Button(removeTitle, role: .destructive, action: onRemove)
                .buttonStyle(.borderless)
                .disabled(model.isBusy)
        }
    }

    private func componentBadge(_ title: String, ok: Bool) -> some View {
        Badge(
            text: title,
            color: ok ? .green : .secondary,
            systemImage: ok ? "checkmark.circle.fill" : "minus.circle"
        )
    }

    private func vulkanStatusSummary(_ st: VulkanRoutingStatus, ready: Bool) -> String {
        if ready {
            if let api = st.icdManifestAPIVersion {
                return st.sessionEnv.isRoutingActive
                    ? L10n.format(.vkStatusActiveVersion, lang, api)
                    : L10n.format(.vkStatusInstalledOffVersion, lang, api)
            }
            return st.sessionEnv.isRoutingActive
                ? L10n.text(.vkStatusActive, lang)
                : L10n.text(.vkStatusInstalledOff, lang)
        }
        return L10n.text(.vkStatusMissing, lang)
    }

    private func wsiModeDescription(_ mode: VulkanWSIPresentMode) -> String {
        switch mode {
        case .auto: return L10n.text(.vkWSIAutoNote, lang)
        case .iosurface: return L10n.text(.vkWSIIosurfaceNote, lang)
        case .metal: return L10n.text(.vkWSIMetalNote, lang)
        case .vramShadow: return L10n.text(.vkWSIVramShadowNote, lang)
        }
    }

    private func routingModeLabel(_ mode: OpenGLRoutingMode) -> String {
        switch mode {
        case .whitelist: return L10n.text(.glWhitelistMode, lang)
        case .denylist: return L10n.text(.glDenylistMode, lang)
        }
    }

    /// Plain-language category; the scanner's internal category id stays in the tooltip.
    private func categoryLabel(_ cat: VulkanAppCategory) -> String {
        switch cat {
        case .cat1LibVulkan: return L10n.text(.vkCatNative, lang)
        case .cat15LibVulkanPath: return L10n.text(.vkCatPath, lang)
        case .cat2DirectMoltenVK: return L10n.text(.vkCatMoltenVK, lang)
        case .cat3WineCrossOver: return L10n.text(.vkCatWine, lang)
        }
    }

    private func engineLabel(_ engine: WineEngineKind) -> String {
        switch engine {
        case .crossover: return "CrossOver"
        case .sikarugir: return "Sikarugir"
        case .kegworks: return "Kegworks"
        case .whisky: return "Whisky"
        case .homebrewWine: return "Homebrew Wine"
        }
    }

    private func pickAppForOpenGLWhitelist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = L10n.text(.glAddAllowlist, lang)
        if panel.runModal() == .OK, let url = panel.url {
            model.addOpenGLWhitelistTarget(url.path)
        }
    }

    private func pickAppForOpenGLDenylist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = L10n.text(.glAddFallback, lang)
        if panel.runModal() == .OK, let url = panel.url {
            model.addOpenGLDenylistTarget(url.path)
        }
    }

    private func pickAppForDenylist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = L10n.text(.vkAddOptOut, lang)
        if panel.runModal() == .OK, let url = panel.url {
            model.addVulkanDenylistTarget(url.path)
        }
    }

    private func categoryColor(_ cat: VulkanAppCategory) -> Color {
        switch cat {
        case .cat1LibVulkan: return .green
        case .cat15LibVulkanPath: return .blue
        case .cat2DirectMoltenVK: return .orange
        case .cat3WineCrossOver: return .purple
        }
    }
}
