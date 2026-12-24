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
    @State private var manualDenyTarget: String = ""
    @State private var manualOpenGLAllowTarget: String = ""
    @State private var manualOpenGLDenyTarget: String = ""
    @State private var showVulkanDetails = false
    @State private var showOpenGLDetails = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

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
            PageHeader(
                title: L10n.text(.vkTitle, lang),
                subtitle: L10n.text(.vkSubtitle, lang)
            ) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

            Form {
                Section {
                    Picker("", selection: $tab) {
                        ForEach(VulkanTab.allCases) { t in
                            Text(L10n.text(t.titleKey, lang)).tag(t)
                        }
                    }
                    .pickerStyle(.segmented)
                    .labelsHidden()
                }

                if let advisory = model.vulkanStatus?.steamRestartAdvisory {
                    Section {
                        HStack(alignment: .top, spacing: 8) {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .foregroundColor(.orange)
                            VStack(alignment: .leading, spacing: 2) {
                                Text(L10n.text(.vkSteamRestart, lang))
                                    .font(.caption).bold()
                                    .foregroundColor(.orange)
                                Text(advisory)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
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
            VStack(alignment: .leading, spacing: 2) {
                Toggle(
                    L10n.text(.vkRouteToggle, lang),
                    isOn: Binding(
                        get: { isEnabled },
                        set: { model.setVulkanGlobalRoutingEnabled($0) }
                    )
                )
                .disabled(model.isBusy)

                Text(L10n.text(.vkRouteNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if let st = model.vulkanStatus {
                let ready = st.icdManifestInstalled && st.icdManifestValid && st.loaderInstalled && st.mvkBridgeInstalled
                HStack(spacing: 8) {
                    Image(systemName: ready ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
                        .foregroundColor(ready ? .green : .orange)
                    Text(vulkanStatusSummary(st, ready: ready))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Spacer()
                }

                DisclosureGroup(L10n.text(.vkRuntimeDetails, lang), isExpanded: $showVulkanDetails) {
                    VStack(alignment: .leading, spacing: 6) {
                        HStack(spacing: 8) {
                            statusPill(L10n.text(.vkPillIcdManifest, lang), ok: st.icdManifestInstalled && st.icdManifestValid)
                            statusPill("libvulkan.1.dylib", ok: st.loaderInstalled)
                            statusPill(L10n.text(.vkPillMvkBridge, lang), ok: st.mvkBridgeInstalled)
                            statusPill(L10n.text(.vkPillSessionEnv, lang), ok: st.sessionEnv.isRoutingActive)
                        }
                        if let api = st.icdManifestAPIVersion {
                            Text(L10n.format(.vkApiLaunchAgent, lang, api, st.launchAgentInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang)))
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                    .padding(.top, 4)
                }
                .font(.caption)
            }

            if !model.vulkanActionMessage.isEmpty {
                Text(model.vulkanActionMessage)
                    .font(.caption)
                    .foregroundColor(model.vulkanActionFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        } header: {
            Text(L10n.text(.vkRoutingSection, lang))
        }
    }

    private var presentationSection: some View {
        Section {
            Picker(L10n.text(.vkPresentMode, lang), selection: $model.selectedVulkanWSIMode) {
                ForEach(VulkanWSIPresentMode.allCases, id: \.self) { mode in
                    Text(mode.displayName).tag(mode)
                }
            }
            .disabled(model.isBusy)

            HStack(alignment: .center, spacing: 8) {
                if model.selectedVulkanWSIMode.isExperimental {
                    Badge(text: L10n.text(.commonExperimental, lang), color: .orange)
                }
                Text(wsiModeDescription(model.selectedVulkanWSIMode))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if model.selectedVulkanWSIMode.isExperimental {
                Text(L10n.text(.vkExperimentalNote, lang))
                    .font(.caption)
                    .foregroundColor(.orange)
            }

            HStack {
                Button(L10n.text(.vkApplyPresentMode, lang)) {
                    model.applyVulkanWSIMode(model.selectedVulkanWSIMode)
                }
                .disabled(model.isBusy || model.selectedVulkanWSIMode == model.vulkanStatus?.wsiPresentMode)
                Spacer()
            }
        } header: {
            Text(L10n.text(.vkPresentationSection, lang))
        }
    }

    private var optOutSection: some View {
        Section {
            Text(L10n.text(.vkOptOutNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            FileDropRow(
                systemImage: "hand.raised.circle",
                message: L10n.text(.vkOptOutDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                onPick: pickAppForDenylist,
                onDropURL: { model.addVulkanDenylistTarget($0.path) }
            )

            HStack {
                TextField(L10n.text(.vkOptOutField, lang), text: $manualDenyTarget)
                    .textFieldStyle(.roundedBorder)
                Button(L10n.text(.vkAddOptOut, lang)) {
                    let value = manualDenyTarget
                    manualDenyTarget = ""
                    model.addVulkanDenylistTarget(value)
                }
                .disabled(model.isBusy || manualDenyTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }

            let entries = model.vulkanStatus?.denylistEntries ?? []
            if entries.isEmpty {
                Text(L10n.text(.vkNoOptOut, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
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
                Button {
                    model.scanVulkanApps()
                } label: {
                    Label(L10n.text(.vkScanApps, lang), systemImage: "magnifyingglass")
                }
                .disabled(model.isBusy || model.isScanningVulkanApps)

                if model.isScanningVulkanApps {
                    ProgressView()
                        .controlSize(.small)
                }
                Spacer()
            }

            if let scan = model.vulkanScanReport {
                if scan.apps.isEmpty {
                    Text(L10n.text(.vkNoAppsFound, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                } else {
                    ForEach(scan.apps) { app in
                        VStack(alignment: .leading, spacing: 4) {
                            HStack {
                                Text(app.name)
                                    .fontWeight(.medium)
                                Badge(text: app.category.displayName, color: categoryColor(app.category))
                                Spacer()
                                if app.category == .cat1LibVulkan || app.category == .cat15LibVulkanPath {
                                    if app.isDenylisted {
                                        Text(L10n.text(.vkUsingMoltenVK, lang))
                                            .font(.caption)
                                            .foregroundColor(.orange)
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
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text(app.appPath)
                                .font(.caption)
                                .foregroundColor(.secondary)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                        .padding(.vertical, 2)
                    }
                }
            } else {
                Text(L10n.text(.vkScanNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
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

            VStack(alignment: .leading, spacing: 2) {
                Picker(L10n.text(.glRoutingMode, lang), selection: Binding<OpenGLRoutingMode>(
                    get: { glMode },
                    set: { model.setOpenGLRoutingMode($0) }
                )) {
                    Text(L10n.text(.glWhitelistMode, lang)).tag(OpenGLRoutingMode.whitelist)
                    Text(L10n.text(.glDenylistMode, lang)).tag(OpenGLRoutingMode.denylist)
                }
                .disabled(model.isBusy)

                Text(glMode == .whitelist ? L10n.text(.glWhitelistNote, lang) : L10n.text(.glDenylistNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 2) {
                Toggle(
                    L10n.text(.glLwjgl, lang),
                    isOn: Binding(
                        get: { lwjglEnabled },
                        set: { model.setOpenGLGlobalLWJGLEnabled($0) }
                    )
                )
                .disabled(model.isBusy)

                Text(L10n.text(.glLwjglNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            HStack(spacing: 10) {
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

                if model.isRunningOpenGLSelfTest {
                    ProgressView()
                        .controlSize(.small)
                }
                Spacer()
            }

            if let testRes = model.openglSelfTestResult {
                VStack(alignment: .leading, spacing: 2) {
                    Text(testRes.summary)
                        .font(.caption)
                        .foregroundColor(testRes.passed ? .green : .red)
                        .textSelection(.enabled)
                    if let ver = testRes.glVersion {
                        Text(L10n.format(.glVersion, lang, ver))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    if let rend = testRes.glRenderer {
                        Text(L10n.format(.glRenderer, lang, rend))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    Text(L10n.format(.glComputeResult, lang, testRes.computePassed ? L10n.text(.commonPass, lang) : L10n.text(.commonFail, lang), testRes.ssboPassed ? L10n.text(.commonPass, lang) : L10n.text(.commonFail, lang)))
                    .font(.caption)
                    .foregroundColor(.secondary)
                }
            }

            DisclosureGroup(L10n.text(.glRuntimeDetails, lang), isExpanded: $showOpenGLDetails) {
                VStack(alignment: .leading, spacing: 8) {
                    if let gl = model.openglStatus {
                        HStack(spacing: 8) {
                            statusPill("GarnetZinkGLDriver", ok: gl.zinkBundleInstalled)
                            statusPill("libEGL.1", ok: gl.eglInstalled)
                            statusPill("Gallium Zink", ok: gl.galliumInstalled)
                            statusPill("libGLESv2.2", ok: gl.glesv2Installed)
                            statusPill("libGLzink", ok: gl.glZinkShimInstalled)
                            statusPill("GLFW 3.4", ok: gl.glfwInstalled)
                            statusPill("Win64 WGL", ok: gl.win64WGLInstalled && gl.win64ManifestValid)
                        }
                        Text(L10n.format(.glModeCaption, lang, gl.routingMode.rawValue, gl.launchAgentInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang), gl.sessionEnv.garnetGLZink ?? L10n.text(.commonNone, lang), gl.sessionEnv.hasGarnetLWJGLTokens ? L10n.text(.commonActive, lang) : L10n.text(.commonOff, lang)))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Text(L10n.text(.glJvmArguments, lang))
                            .font(.caption).bold()
                        Text(OpenGLRoutingManager.minecraftArgs())
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(.secondary)
                            .textSelection(.enabled)
                    }
                }
                .padding(.top, 4)
            }
            .font(.caption)

            if !model.openglActionMessage.isEmpty {
                Text(model.openglActionMessage)
                    .font(.caption)
                    .foregroundColor(model.openglActionFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        } header: {
            Text(L10n.text(.glEnable, lang))
        }
    }

    private var allowlistSection: some View {
        Section {
            Text(L10n.text(.glAllowlistNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            FileDropRow(
                systemImage: "checkmark.seal",
                message: L10n.text(.glAllowlistDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                onPick: pickAppForOpenGLWhitelist,
                onDropURL: { model.addOpenGLWhitelistTarget($0.path) }
            )

            HStack {
                TextField(L10n.text(.glAllowlistField, lang), text: $manualOpenGLAllowTarget)
                    .textFieldStyle(.roundedBorder)
                Button(L10n.text(.glAddAllowlist, lang)) {
                    let value = manualOpenGLAllowTarget
                    manualOpenGLAllowTarget = ""
                    model.addOpenGLWhitelistTarget(value)
                }
                .disabled(model.isBusy || manualOpenGLAllowTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }

            let allowEntries = model.openglStatus?.whitelistEntries ?? []
            if allowEntries.isEmpty {
                Text(L10n.text(.glNoAllowlist, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                ForEach(allowEntries) { entry in
                    HStack(alignment: .center, spacing: 8) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(entry.displayLabel)
                                .fontWeight(.medium)
                            if !entry.executablePath.isEmpty {
                                Text(entry.executablePath)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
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
                            .controlSize(.small)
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
            Text(L10n.text(.glFallbackNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            FileDropRow(
                systemImage: "hand.raised.circle",
                message: L10n.text(.glDenylistDrop, lang),
                buttonTitle: L10n.text(.commonChooseApp, lang),
                disabled: model.isBusy,
                onPick: pickAppForOpenGLDenylist,
                onDropURL: { model.addOpenGLDenylistTarget($0.path) }
            )

            HStack {
                TextField(L10n.text(.glAllowlistField, lang), text: $manualOpenGLDenyTarget)
                    .textFieldStyle(.roundedBorder)
                Button(L10n.text(.glAddFallback, lang)) {
                    let value = manualOpenGLDenyTarget
                    manualOpenGLDenyTarget = ""
                    model.addOpenGLDenylistTarget(value)
                }
                .disabled(model.isBusy || manualOpenGLDenyTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }

            let glEntries = model.openglStatus?.denylistEntries ?? []
            if glEntries.isEmpty {
                Text(L10n.text(.glNoFallback, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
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
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                ForEach(bottles) { bottle in
                    VStack(alignment: .leading, spacing: 4) {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(bottle.name)
                                    .fontWeight(.medium)
                                let strategyLabel = (bottle.activeStrategy ?? bottle.recommendedStrategy).displayName
                                Text("\(bottle.engine.rawValue) · \(strategyLabel)")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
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
                        .font(.caption)
                        .disabled(model.isBusy || (!bottle.opengl46Enabled && !win64Ready))
                        Text(bottle.detail)
                            .font(.caption)
                            .foregroundColor(.secondary)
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
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .lineLimit(1)
                        .truncationMode(.middle)
                }
            }
            Spacer()
            Button(removeTitle, role: .destructive, action: onRemove)
                .buttonStyle(.borderless)
                .controlSize(.small)
                .disabled(model.isBusy)
        }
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

    private func statusPill(_ title: String, ok: Bool) -> some View {
        HStack(spacing: 4) {
            Image(systemName: ok ? "checkmark.circle.fill" : "minus.circle")
                .foregroundColor(ok ? .green : .secondary)
            Text(title)
                .font(.caption2)
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 3)
        .background((ok ? Color.green : Color.secondary).opacity(0.12))
        .cornerRadius(4)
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
